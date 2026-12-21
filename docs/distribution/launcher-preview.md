# Crane Launcher development preview

Open Settings > Add or remove modules... in the desktop. The default profile stores launcher state under Launcher inside the Crane profile. A custom `--profile DIR` uses DIR for both launcher state and the matching desktop engine endpoint. Run commands from the folder containing the binaries. The examples use PowerShell. On macOS and Linux use the executable without .exe.

This is an unsigned test channel. Only use trusted test projects and executables. An approved executable runs as the current user. Signed metadata establishes which root authorized a build and does not sandbox the build.

## Features and updates

Features shows optional modules and the permissions added by each change. Review the complete desired set before applying. Studio includes Packages. Administration includes Networks. Removing a selection preserves its data. The stock desktop does not need the launcher.

Modules are shared libraries shipped in the `modules` folder beside CraneLauncher (`crane_module_packages`, `crane_module_studio`, `crane_module_networks`; Administration is a capability of the Networks module). Applying a change copies each bundled library to `<launcher state>\modules\<id>\<sha256>\` after checking its SHA-256 and records the active build in `modules\<id>\active.json`. Crane rereads the feature profile every two seconds and when it regains focus, verifies the hash again, attaches the library and adds its tab. A library missing from the release folder is downloaded from the update channel and verified first. Removing a module detaches it and keeps its files. The commands below run inside the installed module, so they fail with "Enable ... under Features" until that module is active. The module interface is `modules/module.h`: a versioned C ABI in which every library brings its own runtime and borrows Crane's Dear ImGui context and allocator.

```powershell
$launcher = ".\CraneLauncher.exe"
$plan = & $launcher plan studio admin | ConvertFrom-Json
$plan
& $launcher apply $plan.approval studio admin
& $launcher features
```

Use a new repository and a separate private key directory. Protect the generated development keys and keep them outside all projects. Distribute the initial root through a trusted independent channel.

```powershell
$repo = ".\sample-repository"
$keys = ".\private-keys"
$root = (& $launcher init $repo $keys | ConvertFrom-Json).root
& $launcher publish-native $repo $keys launcher 1.0.0 .\CraneLauncher.exe
$update = & $launcher check-update $repo $root launcher | ConvertFrom-Json
$update
& $launcher update $repo $root launcher $update.approval
& $launcher status $update.root
& $launcher start $update.root launcher
```

Updates uses a different installation for each initial root identity. The trial runs the new executable with --smoke-test and switches the active version only after success. Test Core with `core` and Crane.exe. Publish a higher version for the next trial. Use `rollback ROOT_ID launcher --confirm` to select the previous compatible slot. Keep the original executable for recovery. Automatic replacement of the portable launcher and production bootstrap provisioning are unavailable. The native publishing helper emits one host target per manifest and supports single-file builds only, so a launcher started from an updated slot has no bundled `modules` folder and offers no new modules; modules already installed keep working.

## Developer and package workflow

- Validate and preview a TOML file with `validate MANIFEST` and `preview MANIFEST`. Run `build MANIFEST DIST` and `test MANIFEST DIST` before publishing.
- Use `publish MANIFEST DIST REPO KEYS 0` for the first branch revision. Use the latest revision for further publishes. Use `promote REPO KEYS PACKAGE BRANCH VERSION REVISION` or `withdraw REPO KEYS PACKAGE VERSION`.
- Use `review REPO ROOT_FILE PACKAGE BRANCH` to inspect the publisher, permissions, build and page. Pass the resulting approval as the final argument to `install REPO ROOT_FILE PACKAGE BRANCH APPROVAL`. Repeat the review if the branch changes.
- Use `subscribe REPO ROOT_FILE PACKAGE BRANCH APPROVAL auto` to download verified updates while the launcher is open. The other policies are notify and pin. Use `refresh-subscriptions` for an immediate check. Installation still requires review. Use `unsubscribe ROOT_ID PUBLISHER PACKAGE BRANCH` to stop following a branch.
- Use `list` to find local identities. Use `launch ROOT_ID PUBLISHER PACKAGE BRANCH [PROFILE]`, `verify ROOT_ID PUBLISHER PACKAGE BRANCH` or `uninstall ROOT_ID PUBLISHER PACKAGE BRANCH --confirm`. Uninstall retains application data.

A reader accepts a local directory, HTTPS repository with metadata and targets subdirectories, or `github:OWNER/REPOSITORY/TAG`. To prepare a GitHub Releases asset directory use `github-export REPO NEW_DIRECTORY`. Use a clean repository and inspect every exported file before publishing. The exporter maps logical paths to flat asset names. It does not upload, sign platform binaries or create a GitHub release. Only the local source and export have been exercised end to end here.

## Networks

Create a network with `network-create NAME OFFLINE_BACKUP_PATH`. Keep the root key offline. The network fingerprint is its identity. Confirm it independently before joining.

- Public admission uses `network-invite NET RULE`, `network-export NET NEW_FILE`, then `network-join NET FILE RULE` on each joining device. Anyone with a current signed public rule can enroll. Close it with `network-revoke NET RULE`.
- Private admission uses `network-code NET USE_LIMIT NEW_PRIVATE_FILE`. The code expires after seven days. Send it privately. The applicant runs `network-request NET PRIVATE_FILE NEW_REQUEST_FILE` and sends the request to the owner. Run `network-review NET REQUEST_FILE`, compare the device fingerprint, then `network-approve NET REQUEST_ID` or `network-deny NET REQUEST_ID`. Export a fresh history. The applicant completes enrollment with `network-accept NET HISTORY_FILE`. Remove a member with `network-remove NET MEMBER_ID` or revoke an invitation with `network-cancel-code NET INVITE_ID`.
- Use `network-show NET`, `network-post NET announcements MARKDOWN`, `network-bind NET PUBLISHER PACKAGE BRANCH` and `network-refresh NET`. History is signed but exported files are readable by anyone holding a copy. Keep them private. Private admission does not encrypt individual channels.
- Use `network-send NET [SESSION...]` over an approved Crane tunnel. Accept the delivery in the receiving desktop and run `network-receive NET` there. Send back to synchronize both ways. Alternatively import a signed snapshot with `network-sync NET FILE`. Only a replica of the same pinned network can merge. No central service is required. There is no automatic discovery or continuous synchronization.
- If issuer state is inconsistent, sync the newest history and review it before `network-rotate NET OFFLINE_BACKUP_PATH --confirm`. Rotation invalidates outstanding invitations. The local marker cannot detect rollback of the entire computer including the marker itself.
