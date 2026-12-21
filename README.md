# Crane for Windows, macOS and Linux

Crane uses Dear ImGui and SDL3 with a custom title bar where the window system supports it. Drag files onto the window or use File to choose them. F11 or View > Fullscreen toggles fullscreen.

Download the archive matching your OS and CPU. Use x64 for Intel or AMD desktops and ARM64 for Apple silicon or ARM PCs. Extract the archive and open `Crane.exe` on Windows, `Crane.app` on macOS or `./Crane` on Linux. The Windows executable is self-contained and uses the existing LocalAppData profile. Run as a standard user. Linux requires a desktop with X11 or Wayland and a file picker such as an XDG desktop portal. Window managers may limit Always on top. Builds are unsigned.

## Sending to a group

Choose **Tunnel > Send to multiple people** and create one recipient code per person. Each recipient joins through the usual Crane window. Approve each peer, select recipients, then send the current file selection. Each person can accept or decline independently.

The same engine accepts `cranectl group-host`, `group-list`, `group-approve SESSION`, `group-offer SESSION1,SESSION2 PATH...`, `group-status DELIVERY`, `group-cancel DELIVERY SESSION` and `group-close SESSION`. Use `--json` for structured results. Protect the invitation codes returned by group-list.

## Launcher development preview

Keep `CraneLauncher` alongside the desktop executable and open **Settings > Features**. The portable desktop works independently. The optional launcher includes local feature selection, signed test updates, Packages, Studio and Networks. See the [launcher walkthrough](docs/distribution/launcher-preview.md) before using it. This preview has no production trust root or official update feed.

## Two people on one LAN

1. Open Crane on each PC. Choose display names. Leave Broker empty. Allow Crane on your private network if Windows prompts.
2. One person selects Host a tunnel > Create code, then Copy code. Send the whole code privately. It contains the local address and a one-use random secret. The other person pastes it and clicks Join. The host approves the request. Anyone with the code can present any name.
3. Drop one or more files and folders anywhere in the window to append them to the send queue, or use File > Add files / Add folder. Review the selection and press Send. Receiving shows a scrollable list of paths and sizes before acceptance and during transfer. Hover over a size for exact bytes. The receiver can decline, accept to cache or choose a destination folder. Drag the bottom grips to resize lists or double-click to reset. Drag the divider between side-by-side panels to adjust their widths. Sending and Receiving show separate progress. Between updated clients the sender tracks bytes reported written by the receiving peer. Verified means the entire batch passed its hash checks and was published.
4. File > Open Cache opens the received folder in your system file manager. The default is %LOCALAPPDATA%\Crane\Cache\Received on Windows, ~/Library/Application Support/Crane/Cache/Received on macOS and $XDG_DATA_HOME/Crane/Cache/Received (usually ~/.local/share/Crane/Cache/Received) on Linux. Each completed delivery is a separate folder. Expand a folder in Received cache to see relative paths, types, sizes and local modification times. Scroll inside the table, hover over a path to see its full name, or click Open to browse that delivery in the file manager. Click Refresh after changing files in the file manager. Use the file manager to keep, move or delete deliveries. Closing the tunnel leaves completed files in place. Minimize keeps transfers running. An unexpected termination can leave hidden .crane-part-* directories. Never open files from incomplete batches.
5. Close tunnel ends the session. Start again with a fresh code. New LAN codes are 30 characters and include the routing information in encoded form. Older address#secret codes are accepted. Both peers should update to create and join using the new codes. The app does not erase your clipboard or clipboard history. If a VPN or virtual adapter gets selected, enter the correct LAN IPv4 in File > Settings before hosting.

## Resuming an interrupted delivery

Use updated copies of Crane on both devices. After a disconnect or crash, reopen Crane on the same user profiles, create a fresh invite, join and approve the tunnel. Either person can host. A matching interrupted transfer opens **Resume previous transfer?** on the sender first. If the sender accepts, the receiver gets the same choice with the saved byte count. Both must accept. Crane checks the partial files against the source and sends the remaining bytes to the original destination. Leave the source files and destination unchanged.

**Deny** or **Cancel** discards the incomplete delivery while connected. Closing the tunnel or quitting pauses accepted resumable transfers. A mismatch during verification cancels that delivery. Send a fresh copy if verification fails. A new connection is always required and old invitation codes cannot be reused.

Crane saves transfer metadata (including local paths and a private transfer ticket) in Resume beside the profile and keeps incomplete data in .crane-part-* under the chosen destination. Keep those records private. If you abandon a transfer permanently, you can remove its incomplete folder and corresponding records with Crane closed. Completed deliveries are separate.

## Internet mode (optional, self-hosted)

No public infrastructure is bundled or automatically contacted. Both users must configure the same wss:// broker base URL without a trailing slash. Start CraneBroker (CraneBroker.exe on Windows) 8791 on the server and reverse-proxy WebSocket requests to 127.0.0.1:8791 with a trusted TLS certificate. Preserve /host/ and /join/ paths, allow long idle connections and limit connections and request rates. Avoid logging paths. For a local broker test only, use ws://127.0.0.1:8791. Set an ICE server URI on each PC as needed, e.g. stun:your-host:3478 or turn:user:password@your-host:3478. Use temporary credentials. The broker only exchanges encrypted setup messages. It cannot relay files. Networks that block direct WebRTC may require a separate TURN server.

## Scope and limitations

This is a prototype for trusted peers. LAN and loopback broker tests run on one Windows machine. Cross-network connectivity, relay behavior and performance have not been validated. Do not expose the sample broker publicly without hardening. Avoid accepting untrusted files or using a destination writable by other users.

The architecture document describes the longer-term design. This build uses URL-safe Base64 invites, libsodium secretbox for signaling, WebRTC DTLS and one ordered reliable stream shared by file and control messages. SHA-256 is checked per file. Each direction allows one pending or active batch. Limits are 30,000 entries, 4 MiB manifest, 16 TiB declared size and 64 nested directory levels. Use NTFS for Internet-zone metadata on Windows. macOS requires a destination supporting quarantine attributes. Linux receives files with owner-only permissions and no executable bit. Links and reparse points are unsupported. Do not modify sources or destinations during a transfer. No automatic cleanup of abandoned transfers, identity verification or external security audit. Stock font coverage limits display of some filenames.

## Building from source

Run python3 build.py on macOS or Linux, or .\build.ps1 on Windows. Use a native x64 or ARM64 Python 3.9+ environment, Git, curl, CMake 3.24+ and a C++20 compiler. Windows requires Visual Studio 2022 or later with Desktop C++ and the target architecture tools. For macOS install Xcode command line tools and Homebrew. See .github/workflows/desktop.yml for Linux and macOS development packages.

The script bootstraps a pinned vcpkg checkout under deps, builds the desktop client, broker and tests under build/desktop, runs transfer and headless GUI tests, then stages just the client and notices in build/package. It writes build/Crane-<OS>-<CPU>.zip on Windows and .tar.gz elsewhere. The optional broker is a separate server tool. GitHub Actions builds and tests each platform independently and uploads archives as workflow artifacts. It does not publish releases.

## Dependencies

Dear ImGui 1.92.9b, SDL 3.4.22, libsodium 1.0.22, nlohmann/json 3.12.0 and libdatachannel 0.25.0. See licenses/ in the archive. MPL source and vcpkg patches are available from [libdatachannel](https://github.com/paullouisageneau/libdatachannel/tree/v0.25.0), [libjuice](https://github.com/paullouisageneau/libjuice/tree/v1.7.6) and the [pinned vcpkg ports](https://github.com/microsoft/vcpkg/tree/9818f30a97c7d9a6e00fc86708cd065773d16ec8/ports).

## Command line

`cranectl` talks to the running Crane engine for your profile, or to a headless one started with `cranectl serve`. The desktop hosts the same endpoint while it is open. Nothing runs in the background otherwise.

    cranectl status | jobs [--state S] | job ID | events [--after N] [--follow]
    cranectl host [--name N]
    cranectl join [--name N]          # the join code is read from standard input, never from arguments
    cranectl approve | accept ID | decline ID | cancel ID | resume ID accept|discard | close
    cranectl offer PATH...

Add `--json` for machine output. Decisions need `--yes` or an interactive confirmation. Without either, the command exits with code 3 and prints what it would have approved. Other exit codes: 2 usage, 4 conflict or stale revision, 5 no engine running. Use `--rev N` to act only if a job is still at revision N and `--key K` to make a retry safe.
