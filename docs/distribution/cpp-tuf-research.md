# C++ release verification for PR 04

**Recommended experiment for PR 04.** Evaluate a native C++20 port against [python-tuf v7.0.1](https://github.com/theupdateframework/python-tuf/tree/v7.0.1). Keep the Nexus experiment below as a size comparison. The [TUF implementation list](https://theupdateframework.io/docs/getting-started/) and [public conformance results](https://theupdateframework.github.io/tuf-conformance/) do not list a C++ client. This review found two relevant native options.

## What to port

Use the [TUF client workflow](https://theupdateframework.github.io/specification/latest/) as the contract. Pin the reference source and tests together. Record the upstream commit, applicable license, notices and local changes for translated code. Keep Python in the development environment. A translation is a new implementation and needs its own release evidence.

| Reference | C++ responsibility | First acceptance check |
| --- | --- | --- |
| [Metadata API](https://github.com/theupdateframework/python-tuf/blob/v7.0.1/tuf/api/metadata.py) | Parse bounded metadata, retain signed fields, reproduce canonical bytes and enforce role thresholds through established crypto libraries. Document the supported key schemes. | Compare canonical bytes and accepted roles with the reference. Reject duplicate JSON keys before parsing can discard them. |
| [TrustedMetadataSet](https://github.com/theupdateframework/python-tuf/blob/v7.0.1/tuf/ngclient/_internal/trusted_metadata_set.py) | Port the ordered trust transitions, including sequential root updates, freshness, rollback checks and metadata relationships. | Use the same initial root, fixed test time and metadata sequence in both clients. Compare accepted versions and restart state after each step. |
| [Updater](https://github.com/theupdateframework/python-tuf/blob/v7.0.1/tuf/ngclient/updater.py) | Port refresh, persistence points, consistent snapshot naming, ordered delegation traversal, terminating roles and target lookup. | Run delegated and top-level repositories. Compare authorized paths, lengths and hashes, including missing and unauthorized targets. |
| [Fetcher interface](https://theupdateframework.readthedocs.io/en/latest/api/tuf.ngclient.updater.html) | Supply bounded reads from Crane's local fixtures, HTTPS and peer providers. Keep source selection independent of authorization. | Serve identical repository bytes over each route and compare results. Require complete target verification before installation. |

**First review.** Build the reference runner and fixtures before translating the client. Start with a local repository, offline test keys, a successful refresh, root rotation, an expired timestamp, restart with older metadata and a delegated target. Capture decisions and persisted state, not just a success flag. Use the [official conformance suite](https://github.com/theupdateframework/tuf-conformance) independently. Investigate differences against the specification. Track upstream security fixes and rerun the suite on every port update.

**Extension boundary.** Use signed target custom fields or a verified manifest target for Crane OS, CPU, branch and installation information. Keep subscription policy, scheduling, partial downloads and rollback of installed applications in Crane. Never rewind the repository's trusted state during app rollback. Leave repository generation, private signing keys and publishing out of the client. Unsupported required features must fail closed.

| Candidate | Control available to Crane | Adoption constraint |
| --- | --- | --- |
| [Nimauria Nexus SDK](https://github.com/nimauria/nexus-sdk/tree/fe1054aab3fe7c6cdcd666bf6256d662efed6953/cpp) | The [low-level API](https://github.com/nimauria/nexus-sdk/blob/fe1054aab3fe7c6cdcd666bf6256d662efed6953/cpp/include/nexus/tuf.hpp) accepts MetadataSource and TrustStore implementations. The probe worked without a Nexus service. | MIT project, vendored crypto and JSON. The SDK documents no TUF delegations. Its upstream test fixtures alone cannot establish compatibility with other repositories. |
| [Foundries.io aktualizr-lite](https://github.com/foundriesio/aktualizr-lite/tree/4e5b9c2e1bee2c4ec9a1839ec981a795a7954160) | [RepoSource](https://github.com/foundriesio/aktualizr-lite/blob/4e5b9c2e1bee2c4ec9a1839ec981a795a7954160/include/aktualizr-lite/tuf/tuf.h) supports custom metadata retrieval. | MPL-2.0 project built around libaktualizr, embedded Linux and OSTree. Isolating its verifier and qualifying desktop builds would be a separate port. No size measurement. |

## Windows x64 experiment

At Nexus commit fe1054aab3fe7c6cdcd666bf6256d662efed6953, MSVC 19.52.37029, Release, static CRT. Building all sources as C++20 failed on char8_t and path.u8string() conversions. Setting C++17 in the SDK subdirectory and C++20 for the executable worked without editing SDK sources.

| Executable | Bytes |
| --- | ---: |
| Empty main | 109,056 |
| Local metadata reader, in-memory trust store, refresh, lookup and file verification | 496,128 |
| Difference | 387,072 (378 KiB) |

The difference includes the harness and runtime code pulled in by its calls. Re-measure against the actual launcher. There are no results yet for Windows ARM64, Linux or macOS.

The probe read fixtures/interop/repo using the fixture clock at 2026-06-01 UTC. It started at root 1, refreshed to root 2 and targets 2, and accepted the 51,200-byte Windows x64 launcher 1.1.0 fixture. It rejected a wrong-length file and a same-length copy with one byte changed. Only the verifier was executed. Production must use a trusted current clock and persistent state.

## Integration boundaries for the Nexus comparison

For the planned native implementation, follow the [C++ port guide](TUF_IMPLEMENTATION.md). The top-level-only restriction below applies to the Nexus comparison.

1. Crane selects an approved repository and supplies bounded metadata reads from local storage, GitHub or peers. Scope persistent trusted state to the pinned repository identity. Serialize refreshes per repository. Keep test and production roots separate.
2. The adapter performs refresh and lookup, returning an immutable descriptor bound to repository, target path, version, digest and length. Keep SDK types private. Crane owns native build selection, retries, resumable downloads, UI, staging and rollback. Recheck authorization and verify the complete staged file before activation.
3. Restrict the prototype to top-level targets signed by the Crane project. A delegated catalog requires verification of publisher authority for specific paths. Separate pinned publisher repositories are possible but change onboarding and revocation semantics. Do not silently substitute them for the planned delegation model.
4. Before adoption, run the [TUF conformance suite](https://github.com/theupdateframework/tuf-conformance), test repositories generated independently of Nexus, measure all six targets, test trusted state across restart and interruption, and review maintenance and dependency updates. If delegations are required at launch, compare a [go-tuf v2](https://github.com/theupdateframework/go-tuf) adapter using the same Crane interface.
