# TUF verification results

Windows x64 development run on December 20, 2026, using [tuf-conformance 2.5.0](https://github.com/theupdateframework/tuf-conformance/tree/aaf31821bdf5f2e42f82c995275ebd31240bcf51) and python-tuf 7.0.1. The signed metadata in the generated default repository uses spec_version 1.0.31. Static repositories supply their own metadata. This result does not certify an entire TUF specification revision.

**123 passed, 5 failed, 0 skipped**. No xfail list or test modifications. Keep the production gate closed. The failures are:

| Upstream test | Behavior |
| --- | --- |
| test_download_with_hash_algorithms[hashes1] | Crane requires SHA-256. A target with only SHA-512 is rejected. Both hashes are checked when supplied together. |
| test_snapshot_has_too_few_keys | Crane rejects an impossible snapshot threshold while parsing the rotated root. Upstream expects the client to proceed further and fail later. |
| test_mldsa_keytype_and_scheme, three variants | ML-DSA-44, 65 and 87 are unsupported. |

The client uses libsodium for Ed25519 and hashes and [OpenSSL EVP](https://docs.openssl.org/3.0/man3/EVP_DigestVerifyInit/) for ECDSA P-256/P-384 and RSA-PSS with SHA-256/384/512. The upstream tests exposed an authorization failure when a delegated role was cached under a different parent. The client now refuses multiple parents for one role during a refresh. Extra unsupported hash requirements and succinct roles still fail closed.

## Reproduction

Use a clean upstream checkout with autocrlf disabled. Rewriting the line endings of a signed artifact invalidates its digest. Install the suite in an isolated Python environment. Build the explicitly excluded target with `cmake --build build/desktop --config Release --target crane_conformance`. Run `python tests/tuf/run_conformance.py PATH_TO_SUITE build/desktop/Release/crane_conformance.exe` from the project root. On Linux install faketime and use the native target path. The Windows wrapper places a temporary copy of the test executable named faketime.exe on its subprocess PATH to pass the suite's UTC time to the test policy. Only the adapter uses HTTP on loopback. Neither the clock override nor the adapter is installed.
