# Implementing Crane's C++ TUF client

**PR 04 • Development plan and security guide**  
The Python reference is installed and the local fixture runner works. The native verifier (release/tuf) implements reviews A–D and agrees with the reference on all eight fixture cases. The official conformance suite, sanitizers, fuzzing and independent review are still outstanding. Treat this as a new security implementation. Python's test results belong to Python.

Crane needs to answer one question before installing a release. Does a currently trusted repository authorize these exact bytes at this target path? The client makes that decision. GitHub, peers and the local cache supply bytes. The package resolver decides what the user wants. The installer decides where an authorized artifact can run.

## 1. Reproduce the reference

Use [TUF specification 1.0.37, client workflow §5](https://theupdateframework.github.io/specification/latest/) as the normative baseline. The link tracks latest, so record the reviewed version on upgrades. Use [python-tuf v7.0.1](https://github.com/theupdateframework/python-tuf/tree/v7.0.1) as an executable comparison and [its tests](https://github.com/theupdateframework/python-tuf/tree/v7.0.1/tests) for additional scenarios. For any translation, record the exact source revision, preserve applicable license and attribution notices and identify modified files. Review upstream security changes before each release.

From the project root on Windows, the first two commands recreate the development environment on a new machine. The remaining commands use it directly without shell activation.

~~~powershell
py -3.13 -m venv .venv-tuf
.\.venv-tuf\Scripts\python.exe -m pip install --only-binary=:all: -r tests/tuf/requirements.txt
.\.venv-tuf\Scripts\python.exe -m pip check
.\.venv-tuf\Scripts\python.exe tests/tuf/reference.py
.\.venv-tuf\Scripts\python.exe tests/tuf/reference.py --export .venv-tuf/replay-01
~~~

On macOS and Linux use `python3.13 -m venv .venv-tuf` and `.venv-tuf/bin/python`. Use a new export directory each run. The environment and example outputs stay outside release packages. The [dependency pins](../../tests/tuf/requirements.txt) were exercised on Windows x64 only.

The [runner](../../tests/tuf/reference.py) uses python-tuf's public Updater, a local FetcherInterface and newly generated Ed25519 test keys. It never requests network access. It exports public metadata and example payloads only. Metadata expires after seven days. Regenerate fixtures for CI and feed the same export to both clients in one run. Never configure a production client to accept a fixture root.

### Replay contract for the first C++ executable

Implement `crane_tuf_replay <export-directory>` as a test-only CMake target. Read cases.json in order. Create one temporary trust store per profile for the run. Each row starts a new client. Seed 1.root.json only when bootstrap is true. Serve the files map by logical request name, returning missing for absent entries. The map is test data, never executable input. Verify the requested path against the payload file. Report case, stage, normalized decision, persisted versions and requested names as JSON. Keep expected results out of the client under test.

| Case | Python observation | Native requirement |
| --- | --- | --- |
| rotation-and-delegation | Accepted with root 2, timestamp 2 and snapshot, targets and studio at 1 | Resolve apps/atlas.bin through studio and verify the complete payload |
| restart-rollback | BadVersionNumberError | Reject timestamp 1 after reopening the same profile. Retain trusted timestamp 2 |
| restart-recovery | Accepted | Reuse trusted current metadata after the rejected replay |
| old-signer-only and new-signer-only | UnsignedMetadataError for each | Reject root 2 if either root threshold is unmet. Keep root 1 |
| expired | ExpiredMetadataError | Block the expired timestamp before authorizing content |
| outside-scope | Absent | A studio entry for private/outside.bin grants no authority outside apps/* |
| changed-content | LengthOrHashMismatchError | Reject a changed byte even when length matches |

Compare outcome, failure stage, authorized descriptor and durable trust state. Request traces help debug different cache behavior. For accepted cases compare target length and hashes against the signed studio fixture. A difference requires review against the specification. Record any intentional stricter Crane limit with a regression case. Never use a second verifier as a fallback after a rejection.

## 2. Set boundaries before porting

Create a C++20 static target `crane_tuf` in `release/tuf/`. Link it only to the optional updater, Packages and test executables. Keep Python, private keys, GUI, peer discovery and installer code out of the library. Reuse libsodium for Ed25519 and SHA-256. Isolate JSON representation behind the codec. Use standard C++20 error types or a project Result wrapper. Do not expose mutable verified structures.

| Proposed file | Responsibility | Read alongside |
| --- | --- | --- |
| codec.cpp | Strict UTF-8 decoding, bounded parsing and canonical signed bytes | [JSON serialization](https://github.com/theupdateframework/python-tuf/blob/v7.0.1/tuf/api/serialization/json.py) and [canonical encoder](https://github.com/secure-systems-lab/securesystemslib/blob/v1.6.0/securesystemslib/formats.py) |
| roles.cpp | Typed metadata, roles, key IDs, thresholds, delegation matching and target checks | [Metadata](https://github.com/theupdateframework/python-tuf/blob/v7.0.1/tuf/api/metadata.py) and [payload types](https://github.com/theupdateframework/python-tuf/blob/v7.0.1/tuf/api/_payload.py) |
| trusted_set.cpp | Ordered transitions and version, signature and expiry invariants | [TrustedMetadataSet](https://github.com/theupdateframework/python-tuf/blob/v7.0.1/tuf/ngclient/_internal/trusted_metadata_set.py) |
| updater.cpp | Refresh, cache revalidation, consistent snapshots and lookup | [Updater](https://github.com/theupdateframework/python-tuf/blob/v7.0.1/tuf/ngclient/updater.py) |
| source.hpp | Bounded metadata reads with missing, denied, offline and transient outcomes | [FetcherInterface](https://github.com/theupdateframework/python-tuf/blob/v7.0.1/tuf/ngclient/fetcher.py) |
| store.cpp | Durable root chain, role bytes and committed generation per repository | Updater persistence methods plus Crane's SQLite transaction conventions |

**Public operations.** Open a repository using an explicitly provisioned anchor and isolated store. Refresh returns a read-only session bound to repository, trust generation and reference time. Lookup takes that session and a logical path. Return either a verified target descriptor, a verified absence or a typed failure. Verify accepts the descriptor and a staged file handle. Before activation revalidate eligibility against current trust, freshness and local policy. A changed target digest invalidates the plan. Data from a stale session cannot authorize another repository.

**Supported profile.** Start with standard TUF JSON envelopes, Ed25519 keys and SHA-256 target hashes. Require SHA-256 for every Crane target. Support both consistent and ordinary snapshot naming. Preserve unknown signed fields during signature verification. Reject unsupported required semantics, unsupported hash requirements or unsatisfiable signature thresholds. Report unsupported repository profiles explicitly. Expand schemes only with new independent vectors. Keep the supported feature list visible alongside conformance results.

## 3. Implement trust in this order

### Review A · Codec and signature checks

Reject malformed UTF-8, duplicate object keys before conversion to a map, trailing data, invalid integers, unsupported numeric forms, invalid UTC expiry values and overflow. Limit nesting, item counts and lengths before allocating. Start at depth 32 and 100,000 parsed values per file. Treat stricter limits than upstream as local policy.

Canonicalize the entire signed object using the reference encoder's exact ordering and escaping. Do not sign or verify a reconstruction from typed fields. Compare bytes against Python for reordered fields, unknown nested content, Unicode, quotes, backslashes and control characters. Ordinary JSON dump output is insufficient evidence. Verify the permitted scheme and exact key and signature lengths before calling the library. Count distinct authorized key IDs only once. Reject malformed duplicate signatures and invalid thresholds. Never allow a child to select its own authorizing keys.

**Exit** — independently generated canonical byte vectors agree. A two-of-three role accepts two distinct authorized signatures and rejects repeated copies of one signature. Check invalid keys, bad encodings and unrecognized schemes without uncaught exceptions.

### Review B · Root and durable storage

Provision the initial root out of band. A network recommendation or successful download cannot bootstrap trust. Separate first-party, publisher and test stores by policy domain and pinned initial identity. Root rotation retains that identity. Only one writer per repository may refresh. Use a process lock and generation check. Keep database transactions short and avoid holding a write transaction during network I/O.

1. Load the durable root from previously trusted state. Validate its structure and self-threshold. A missing or corrupt initialized store requires recovery. Never silently reset to the binary's original root.
2. Capture one UTC reference time for the cycle. Request exactly the next numbered root. For each transition verify the old root threshold and the new self-threshold over the same candidate. Require exactly version N+1. Persist each accepted root before advancing. An expired intermediate root can authorize its successor. The final root must be current.
3. Treat a genuinely absent next root as end of chain. A timeout, permission denial, invalid signature or exhausted rotation budget cannot prove the current root is latest. Stop with a specific error. Python also treats HTTP 403 as end of chain. Crane should distinguish access denial, particularly for private repositories.
4. Follow specification §5.3 for timestamp or snapshot key rotation. Journal the required invalidation of both cached roles with the accepted root transition so a crash cannot skip it. Do not reset rollback state on unrelated failures. Resume interrupted recovery before ordinary refresh.

Store original bytes, role, version, digest, expiry, parent context and generation. Commit each authorized metadata transition durably. Keep the complete installable view separate from partial progress. Revalidate cached bytes against their current parent on reuse. If the OS permits restoring an entire old profile, local counters alone cannot establish that the state is newest. Document that limitation. Treat a detected clock rollback as a reason to suspend new activation until trustworthy time is available.

**Exit** — pass both single-signer rejection cases and a successful rotation. Add skipped roots, expired intermediate and final roots, key replacement, exhausted budgets, profile isolation, disk-full writes and crash/reopen at each commit.

### Review C · Timestamp, snapshot and top-level targets

Use the [reference limits](https://github.com/theupdateframework/python-tuf/blob/v7.0.1/tuf/ngclient/config.py) initially. Cap root at 512,000 bytes, timestamp at 16,384, snapshot at 2,000,000 and each targets role at 5,000,000. Bound the actual streamed body including decoded output. Apply a smaller authenticated length when present. Cap root rotations at 256 and delegation traversal at 32 roles. Enforce separate aggregate memory, elapsed time and cancellation budgets.

| Transition | Required checks before use |
| --- | --- |
| Timestamp | Fetch timestamp.json without a version prefix. Verify root-authorized threshold. Reject version rollback and rollback of the referenced snapshot. Equal version cannot replace trusted bytes or extend expiry. Ignore the candidate and use only a still-valid previously trusted chain. Require expiry strictly after the cycle start. |
| Snapshot | Use the timestamp's exact version and any signed length and hashes. Verify bytes before parsing when specified. Verify the snapshot threshold and expiry. Reject disappearance of previously recorded targets metadata or a version decrease for any such role under the applicable trust history. |
| Targets | Require the snapshot entry, verify its length and hashes when given, then check threshold, exact version and expiry. Apply the same binding to delegated roles using the appropriate parent. |

With consistent snapshots use numbered snapshot and targets metadata names and the signed hash prefix on the target basename. Keep logical target paths unchanged for authorization. In ordinary mode use unprefixed names. Root updates always use numbered names. Never downgrade to an alternate naming mode because a fetch failed.

**Exit** — replay expiry, restart rollback and recovery. Add valid repeated timestamps, expired equal timestamps, mismatched snapshot hashes, omitted roles, stale caches and conflicting mirrors. An expired repository may leave an existing application usable under local policy. It cannot approve a fresh install.

### Review D · Delegation and artifact verification

Start with top-level targets. Check the current role before its children. Follow matching delegations in declared preorder depth-first order, enforcing the complete path of authority. Match TUF path patterns and hash prefixes according to the reference. Avoid OS-specific glob and case rules. Bound cycles and repeated visits. Apply terminating rules even if a matching subtree yields no target. Never continue past an authorization or retrieval error as if the role were empty. Implement succinct roles with independent fixtures before claiming support. Until then reject those repositories explicitly.

Return a descriptor binding repository identity, logical path, authorizing role chain, metadata generation, target length, hashes and signed custom fields. A valid target may be incompatible with the host. Resolve CPU, OS and branch only from authenticated package information. Preserve publisher identity when a network recommends a package. Never trust a URL or filename as an authorization decision.

The scheduler may mix permitted sources for chunks. Verify chunk maps only if their digest is signed. Always verify final length and full hash against the descriptor on the staged bytes. Keep the verified file protected from replacement through activation. Recheck trust after a long download and abort on a revoked digest, newer conflicting target or withdrawn local consent. Rolling back application files leaves repository trust intact.

**Exit** — pass the delegated, outside-scope and changed-content examples. Add conflicting sibling roles, terminating misses, cycles, different parent keys, path escaping, same-size corrupt data and a metadata change between download and activation.

## 4. Release criteria and extensions

Expose distinct results for unsupported profile, malformed data, untrusted signer, rollback, expiry, missing target, transport failure, storage failure and exhausted budget. Include the failed role and version in logs. Never log credentials, raw private URLs or private target inventories. Recover transient transport failures within the same authorization scope. Verification failures cannot enable a weaker path.

1. Run the local reference runner and native replay in CI on every verifier change. Pin Python dependencies and the upstream reference revision. Compare decisions, state and target identities. Record reviewed differences. Avoid a production link to test clocks, fixtures or alternate root overrides.
2. Implement the [official TUF conformance adapter](https://github.com/theupdateframework/tuf-conformance) independently of the fixture runner. Publish passed, failed, skipped and unsupported cases with pinned suite and spec revisions. Resolve every applicable failure before enabling updates.
3. Exercise malformed inputs under sanitizers, bounded parser fuzzing, concurrent readers, interrupted commits, clock errors, unavailable storage and rollback recovery. Test GitHub and multiple peers returning the same authenticated bytes. Compare signed repository output from another toolchain.
4. Build on Windows, macOS and Linux for x64 and ARM64. Record compressed and installed size deltas, dependency list, peak memory, refresh latency and native test results for each. Verify a stock build has no TUF dependency. Obtain independent review of the port and its persistence boundary before production adoption.

Keep extensions inside signed target custom metadata or a separately verified package manifest. New source providers implement bounded reads. New package types consume verified descriptors. Neither can skip client checks. Keep signing tooling separate from the client. Retain the established-client option behind the same interface until this port qualifies.

**Current evidence** — the Python runner exercises eight local cases using in-memory generated signing keys, filesystem trust state and a fresh Updater instance on each row. It does not simulate a process crash, run the official suite, measure the native port or certify any production build.
