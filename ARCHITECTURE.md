# Crane

See the [v1 decisions and release gates](docs/distribution/decisions.md) and [package schema](docs/distribution/package.schema.json) for the proposed implementation contract.

For the proposed cross-platform launcher, feature lifecycle and package delivery, start with the [architecture blueprint](docs/distribution/blueprint.md) and [workflow reference](docs/distribution/README.md). The Windows design below records the original transfer prototype.

Windows desktop app for sending files and folders between two people. No account, public file listing or shared drive. Both people can send on the same connection. A folder is a snapshot of its contents, never a live sync or remote browsing permission.

## The first minute

1. Set a display name, editable later in File > Settings. Default to "Guest". Never send the Windows account name by default.
2. Click Create tunnel and copy the temporary join code. Send it privately. The other person pastes it into Join tunnel.
3. The host sees the requested display name and approves or denies the join. Both sides see Connected, peer name and Direct or Relayed.
4. Drop files or folders anywhere in the main pane, or use File > Send files / Send folder. Review and send. The recipient sees names, count and size before accepting. One click accepts the entire batch into the cache. Save As lets them pick another destination.
5. Both sides see progress, speed and Cancel. On completion the recipient can Show in Explorer or Keep. Either user can close the tunnel. Completed downloads remain accessible offline.

## UI contract

Use C++20, CMake, unmodified upstream Dear ImGui and its stock Win32 and DirectX 11 backends. Pin an upstream revision in Crane. No dependency on a sibling project, custom style, fonts, icon pack or changes to ImGui source.

    Crane   File   Tunnel   View   Help                         [ _ ] [ [] ] [ X ]
    -------------------------------------------------------------------------------
    Display name [ Guest        ]          Disconnected
    [ Create tunnel ]    Join code [                         ] [ Join ]
    -------------------------------------------------------------------------------
    Incoming    Outgoing    Received
    Name                   Peer          Size       Progress       Speed     Action
    -------------------------------------------------------------------------------
    Drop files or folders here                                   [ Open cache ]

- Use BeginMainMenuBar for the top strip. Right-align stock SmallButton controls. Minimize, maximize/restore and close call the native window host. F11 and View > Fullscreen toggle borderless monitor fullscreen and restore prior placement. Keep the controls visible in fullscreen.
- Preserve standard resizing, snap, double-click, Alt+F4 and per-monitor DPI. Only unused strip space is draggable. Respect active menus, popups and buttons. Use native file and folder pickers and OLE drop paths.
- File menu contains Send files, Send folder, Open Cache, Clear Cache, Settings, Exit. Tunnel contains Create, Join, Copy code, Close. Copy is disabled once paired. View contains the transfer tabs and Fullscreen. Help contains About and connection troubleshooting.
- Connected state replaces the join form with the peer, route and Close tunnel. Never display active secrets in the transfer list. Closing with active transfers asks once. Minimize leaves transfers running.
- Render an immutable snapshot of transfers keyed by stable IDs. Coalesce progress updates. Wait for input or a state change while idle. No network waits, hashing, directory walks or blocking file I/O on the render thread.

## Process boundaries

    Crane.exe                                      Crane.exe
    Win32 + ImGui                                  Win32 + ImGui
           | commands / events                            |
    Session controller ---- encrypted signaling ---- Session controller
           |                  via broker                  |
    Transfer engine <======= WebRTC data channels =====> Transfer engine
           |                direct or TURN                |
    Source reader / inbox                          Source reader / inbox

The broker and TURN relay are separate deployment components. A code alone cannot locate two machines on the Internet without rendezvous infrastructure. Use one small public WSS broker, STUN for address discovery and a TURN service for difficult networks. Direct is preferred. If direct-only is selected, disable relay and explain failed connectivity. Show when relay bandwidth is being used. A TURN relay forwards encrypted packets and incurs bandwidth costs. Direct connections can expose network addresses to the peer.

### Ownership and implementation layout

| Path | Owns |
| --- | --- |
| app/ | Win32 window, D3D11, ImGui menu and tabs, file pickers, OLE drops, shell actions |
| core/ | Session and transfer state machines, typed commands/events, bounded queues, timers |
| net/ | Broker client, invite handling, WebRTC transport, channel backpressure |
| transfer/ | Folder enumeration, manifest protocol, chunk scheduler, verification |
| storage/ | Safe path creation, staging, cache index, Keep, cleanup and recovery |
| broker/ | WSS rendezvous service, room leases, rate limits, short-lived TURN credentials |
| tests/ | Fake transport and clock, filesystem tests, two-process integration and benchmarks |

CMake targets crane_core, crane_desktop, crane_broker and crane_tests. Keep ImGui, Windows handles and network library types out of core. Use libdatachannel for WebRTC. Start with in-process loopback behind the same transport interface. Use maintained libraries for cryptography, serialization and TLS. Pin versions when scaffolding the build.

The session controller owns mutable session state on one event loop. Network callbacks enqueue messages or ownership of bounded buffers. A small pool performs disk reads, ordered hashing and writes. A generation number on every asynchronous result prevents stale completions from reviving a closed session. Never wait for a worker while holding the event queue lock.

## Joining and closing

    Idle -> Waiting / Joining -> Pending approval -> Connecting -> Connected
    Any active state -> Closing -> Idle

- One open tunnel per app in v1. Generate a fresh random 128-bit secret with the OS CSPRNG. Encode as a copyable 26-character Base32 code, grouped for readability. Accept case-insensitive paste and ignore grouping separators. Do not substitute a short numeric PIN.
- With libsodium derive separate room locator and signaling keys from the secret using domain-separated KDF contexts. Send only the locator to the broker. Encrypt and authenticate offers, answers, ICE candidates and peer metadata end to end with XChaCha20-Poly1305 and fresh random nonces. Bind protocol version, room, roles, fresh attempt ID and sequence to authenticated data. Reject stale attempts, duplicates and unexpected state transitions. Authenticate the entire WebRTC description including DTLS fingerprints before applying it.
- The broker atomically reserves one joining slot. Prove possession of the secret using a fresh authenticated challenge before prompting the host. Display names are labels only. Denial or handshake failure destroys the invite. A new attempt gets a new code. Apply connection, message size and attempt limits.
- After pairing, lock the room to those two sockets and erase the invitation secret when setup finishes. The tunnel stays active until closed. A copied invite cannot add a third participant or reconnect after closing. Never log codes or persist them to disk.
- The host renews an unanswered invitation while its window is open. A lost heartbeat expires the room lease after 60 seconds. Once connected, the data channel carries liveness messages. On either side closing, send CLOSE if possible, revoke the room, stop queued work, close channels and release keys. After unexpected peer loss allow 30 seconds for transient recovery, then close. A broker outage alone does not kill an established direct transfer.
- Review the handshake and replay tests before public deployment. Rate-limit TURN issuance and use expiring credentials. Do not ship static relay secrets.

## Transfer protocol v1

Reliable ordered control and bulk channels on one peer connection. Versioned bounded binary messages with explicit lengths, network byte order and checked arithmetic. Negotiate limits during HELLO. Session-unique transfer IDs identify concurrently active batches in both directions.

    Sender                         Receiver
    OFFER + MANIFEST pages    ->
                              <-   ACCEPT + initial credit | DECLINE
    DATA chunks               ->
                              <-   CREDIT as buffers drain
    FILE_END + SHA-256        ->
                              <-   FILE_OK | ERROR
    BATCH_END                 ->
                              <-   COMMITTED

- OFFER contains count and total bytes. Stream manifest pages with entry ID, parent ID, kind, one UTF-8 path component and exact file size. Preserve empty directories. Require parents before children. Limit depth, total bytes, manifest size and entry count before allocation. Never send absolute source paths.
- No payload before acceptance. Reserve receive space including simultaneous transfers. No automatic opening, execution, extraction or overwrite. Exclude symlinks, junctions, other reparse points and special files. Report exclusions before sending. Reject trees whose source changes during enumeration or transfer.
- DATA carries transfer ID, file ID, offset, length and bytes. Reject unknown, overlapping, out-of-order or oversized writes. Use sequential disk reads into reusable buffers. Start with 1 MiB disk reads, 16 KiB wire messages capped by negotiated peer limits including headers, and 8 MiB outstanding receive credit per direction. These are tuning defaults. Avoid a round trip for every message. Bound the transport queue with buffered-amount notifications. Schedule small files fairly alongside large ones.
- Hash incrementally on each side using Windows CNG SHA-256. FILE_END and BATCH_END may arrive ahead of data on separate channels. Wait for all declared bytes and file confirmations before publishing. Reject a size or digest mismatch. A successful send means the receiver committed it.
- Either side can CANCEL. Stop new reads, discard late messages for retired IDs, delete incomplete staging data and leave unrelated transfers running. A disconnect cancels unfinished batches in v1. Cross-session resume is deferred.

## Received files and cache

Default inbox is %LOCALAPPDATA%\Crane\Cache\Received. File > Open Cache opens that folder in Explorer. Keep incomplete data under a separate sibling Staging directory. Use per-user permissions. Do not use the global temporary directory for the only copy of received files.

- Stage each batch under a random private directory. Validate names on receipt. Reject absolute paths, dot components, separators, alternate streams, device names, trailing spaces/dots, duplicate case-insensitive destinations and unsafe Unicode conversions. Use handle-based containment checks and refuse reparse traversal, including at final publication.
- After complete verification publish by same-volume non-overwriting rename into a uniquely named batch folder. For Save As, stage on the destination volume. Apply Windows Internet-zone provenance to incoming files where supported and preserve it on Keep. Report when a destination cannot retain it.
- Keep moves selected files to a permanent user-chosen folder. Across volumes copy, verify and finalize before removing the cached copy. Handle files already moved in Explorer. Cache cleanup must never follow links or delete unrelated user-created files.
- Default retention is manual. Closing a tunnel or exiting never deletes completed files. Show cache size, free space and an optional auto-clean setting with an explicit retention period. Clear Cache previews managed files and bytes and requires confirmation. Remove abandoned partial data on startup after confirming no live owner.
- Keep a local index of IDs, relative paths, sizes, hashes, completion times and display names. Reconcile after a crash. No join codes in the index.

## Delivery order and tests

1. Desktop shell and inbox. Validate window controls, drag/drop, file dialogs, cache navigation and retention using a fake peer.
2. Loopback transfer engine. Transfer a zero-byte file, nested empty folders, Unicode names, duplicate basenames, 10,000 tiny files and a file larger than 4 GiB. Test wrong hashes, disk full, cancellation, path traversal and reparse races.
3. Two desktop processes. Implement encrypted signaling and WebRTC. Test competing joins, incorrect codes, replay, refusal, closing from either side and process death. Verify a closed code cannot be reused.
4. Two physical networks. Verify direct and forced TURN paths, relay failure, slow receivers and simultaneous bidirectional transfers. Test a broker restart during a direct transfer.
5. Tune using time to first byte, sustained MiB/s, peak memory, UI frame time and CPU load. Compare direct LAN throughput to a plain local network copy on the same disks. Measure small-file batches separately.

Deferred features include persistent contacts, multi-peer rooms, background service, cross-session resume and mobile clients.

## Technical references

- [libdatachannel](https://github.com/paullouisageneau/libdatachannel)
- [WebRTC data channels, RFC 8831](https://www.rfc-editor.org/rfc/rfc8831.html)
- [libsodium XChaCha20-Poly1305](https://doc.libsodium.org/secret-key_cryptography/aead/chacha20-poly1305/xchacha20-poly1305_construction)
