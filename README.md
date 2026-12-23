# Crane for Windows, macOS and Linux

Crane uses Dear ImGui and SDL3 with a custom title bar where the window system supports it. Drag files onto the window or use File to choose them. F11 or View > Fullscreen toggles fullscreen.

Download the archive matching your OS and CPU. Use x64 for Intel or AMD desktops and ARM64 for Apple silicon or ARM PCs. Extract the archive and open `CraneLauncher` (`CraneLauncher.exe` on Windows). It is also all you need to send someone: on its own it downloads the newest signed Crane for their computer and installs it. The Windows executable is self-contained and uses the existing LocalAppData profile. Run as a standard user. Linux requires a desktop with X11 or Wayland and a file picker such as an XDG desktop portal. Window managers may limit Always on top. Builds are unsigned.

## Sending to a group

Choose **Tunnel > Send to multiple people** and create one recipient code per person. Each recipient joins through the usual Crane window. Approve each peer, select recipients, then send the current file selection. Each person can accept or decline independently.

The same engine accepts `cranectl group-host`, `group-list`, `group-approve SESSION`, `group-offer SESSION1,SESSION2 PATH...`, `group-status DELIVERY`, `group-cancel DELIVERY SESSION` and `group-close SESSION`. Use `--json` for structured results. Protect the invitation codes returned by group-list.

## Launcher

Open `CraneLauncher`. The first time, it lists the modules with their download sizes: tick the ones you want (Crane itself works without any), then **Install Crane**. Only Crane and the ticked modules are downloaded. It copies itself and the files for your computer into `%LOCALAPPDATA%\Programs\Crane` (macOS `~/Applications/Crane`, Linux `~/.local/opt/Crane`) for your user only, without administrator rights, and adds a Start menu shortcut, an optional desktop shortcut and an entry under Settings > Apps whose Uninstall opens the launcher's uninstall dialog. **Run without installing** keeps using the folder you opened it from. `CraneLauncher install-crane [--desktop-shortcut] [--modules packages,networks]` does the same from a terminal.

The launcher picks the files for your computer from `releases/<os>/<cpu>/` (for example `releases/windows/x64/`, or `releases/macos/arm64/`) beside it: Crane, its tools and the modules, listed with their SHA-256 in that folder's `release.json`. The first time it shows its screen: tick modules and press **Apply changes**, or just **Launch Crane**. After that, opening the launcher starts Crane directly; reopen the screen from Crane with **Settings > Add or remove modules...** or the **+** tab, where **Apply changes** downloads any new module and restarts Crane with it.

**Updates** come from Crane's signed update channel on GitHub (the `updates` release of the project). The launcher checks it when its screen opens, or with **Check for updates**; **Download and restart** fetches the newer set for your computer into your profile, checks every file against Crane's signing keys, moves your modules to it and restarts Crane from it. It downloads only what changed: files that are the same are copied from the version you have, and changed files fetch only their changed 128 KB pieces. A file that does not match is refused. With no channel or no internet, the launcher simply uses its own releases folder. The updated Crane also replaces an older installed launcher the first time it starts.

**File > Uninstall Crane...** (or `CraneLauncher uninstall --confirm`, adding `--data` and `--received` to delete those too) removes Crane, the launcher, its releases folder and downloaded updates, and stops start-at-login. Your settings and received files are kept unless you tick them. Modules (Packages, Studio, Networks and Administration) appear in Crane as tabs after **Home** (Ctrl+1, Ctrl+2, ... or the View menu switch between them); a missing or changed module file is refused with a short message and never stops Crane. Publishing to the channel is described in [docs/distribution/publishing.md](docs/distribution/publishing.md).
## Connecting two people, across the internet or on one network

1. Open Crane on each PC and choose display names. No server is needed and there is nothing to set up. Allow Crane on private and public networks if Windows prompts.
2. One person selects Host a tunnel > Create code, then Copy code, and sends the short code (a UUID such as `8e24ac44-8ee8-4806-a56e-6b1bd2468413`) by any chat app. The other person pastes it under Join a tunnel and clicks Join.
3. The host is asked to let them in and clicks Approve. There is no reply code: the two apps swap their sealed connection details through Crane's meeting point (below). A code works once, for 24 hours. Crane's public address is hidden; **Show address** reveals it. If the meeting point cannot be reached, Crane falls back to a long code and a reply code that you send back by hand.
4. Drop one or more files and folders anywhere in the window to append them to the send queue, or use File > Add files / Add folder. Review the selection and press Send. Receiving shows a scrollable list of paths and sizes before acceptance and during transfer. Hover over a size for exact bytes. The receiver can decline, accept to cache or choose a destination folder. Drag the bottom grips to resize lists or double-click to reset. Drag the divider between side-by-side panels to adjust their widths. Sending and Receiving show separate progress. Between updated clients the sender tracks bytes reported written by the receiving peer. Verified means the entire batch passed its hash checks and was published.
5. File > Open Cache opens the received folder in your system file manager. The default is %LOCALAPPDATA%\Crane\Cache\Received on Windows, ~/Library/Application Support/Crane/Cache/Received on macOS and $XDG_DATA_HOME/Crane/Cache/Received (usually ~/.local/share/Crane/Cache/Received) on Linux. Each completed delivery is a separate folder. Expand a folder in Received cache to see relative paths, types, sizes and local modification times. Scroll inside the table, hover over a path to see its full name, or click Open to browse that delivery in the file manager. Click Refresh after changing files in the file manager. Use the file manager to keep, move or delete deliveries. Closing the tunnel leaves completed files in place. Minimize keeps transfers running. An unexpected termination can leave hidden .crane-part-* directories. Never open files from incomplete batches.
6. Close tunnel ends the session. Start again with a fresh code. Codes are about 180 (invite) and 270 (reply) characters of URL-safe Base64. Codes from Crane versions before direct invitations are refused with a request for a new code. The app does not erase your clipboard or clipboard history. If a VPN or virtual adapter gets selected, enter the correct LAN IPv4 in File > Settings before hosting.

## Networks

With the Networks module, the Networks tab lists your networks down the left, like a chat app's server list, with **Create a network** and **Join with a code** below them. A red dot marks a network where someone is waiting to be let in.

1. **Create a network** needs only a name. Crane keeps the owner keys and saves a recovery key under the profile's `recovery` folder; copy it somewhere safe, such as a USB drive. Creating needs the Administration module.
2. In the network's **Invite** tab, **Invite someone** gives a one-use code. Send it to one person.
3. They paste it under **Join with a code**. You see "Someone used your invite code" (also as a small window when the tab is hidden) and click **Let them in**. They are a member. Nothing else changes hands: the private invitation, their request and the network's signed history travel sealed through the meeting point, and Crane deletes the temporary files it makes. Keep Crane open on both sides until it finishes; open invites carry on after a restart. A code works once, for 24 hours.
4. **Overview** shows announcements, newest first, with one scrolling tab per channel. **Members** lists who is in, with a search box and a green dot for anyone online. Owners can remove members there. **Packages** lists the packages the owner has shared, by category, and **Get** installs one through the Packages module after showing what it is. **Admin** posts announcements to a channel and manages keys. **Advanced** keeps the file-based tools for offline exchange. `CraneLauncher network-share`, `network-redeem`, `network-check`, `network-let-in` and `network-cancel-invite` do the same from a terminal.
5. **Visible to members**, at the top of each network, is off by default. While it is off, members don't see that you are online, though you can still see others. Click your name at the bottom of the sidebar to choose the name people see.
6. Owners share a package from the **Packages** tab: anything published with Studio or installed with the Packages tab can be added with a category. Members install it from the same signed source, or straight from the owner's computer (while Crane is open there) when the owner published it.

Networks keep themselves current. Announcements, packages and member changes reach everyone who has Crane open within a second or so, and everyone else when they next open it, even if the owner is offline by then. The signed history is kept, encrypted, at the meeting point under a name and key that only holders of the history can work out, and every change is still checked against the owner's signature. A copy unused for 180 days is deleted there. Someone removed from a network keeps the key to its history, so treat announcements as readable by former members.

## Friends, messages and files

Friends are in the sidebar of the Networks tab, and don't have to share a network with you.

- **Adding a friend.** Click **+ Add a friend** and enter their friend code (yours is on the same page), or **Add friend** next to someone in a network's Members list. They have to accept. Declining isn't reported to the person who asked.
- **Messages** are signed by the sender and encrypted so that only the receiver can read them. They arrive at once, or when your friend next opens Crane: the meeting point holds them for up to 30 days. Each one shows whether it was sent and delivered. The history is stored unencrypted in the profile's `people` folder on each computer.
- **Files and folders** go straight from one computer to the other. The receiver chooses **Download** or **Decline** in the chat. Both need Crane open at the same time; a download that is cut off carries on where it stopped. The offer lasts 30 days, and the files must stay where they are, unchanged, until then.
- Friends see when your Crane is open. **Visible to members** doesn't change that.

From a terminal: `CraneLauncher network-people`, `network-friend-add <code>`, `network-friend-answer <request> yes|no`, `network-friend-remove`, `network-message <friend> <text>`, `network-messages <friend>`, `network-send-files <friend> <paths>`, `network-take-files <friend> <message>`, `network-stop-files`. `network-live <seconds>` stays connected, as the window does.

## Publishing a program or files

1. In **Studio**, press **New package** and choose the folder (or file) to publish. Subfolders are kept. For a program or game, Crane suggests which program to run.
2. Give it a name, your publisher name and a version. **Install folder name** is what Crane suggests to whoever installs it. Tick the shortcuts to suggest. **Launch options** and **Page and details** hold everything else, and there is no manifest to write.
3. Press **Publish**. Crane packs the folder, test-installs it when it fits this computer, signs it and raises the version for next time. The signing keys and repository are made the first time, in the profile's `studio` folder. Back that folder up: without its keys you can't publish updates to the same packages. Signatures last 180 days, and publishing anything renews them.
4. In **Packages**, press **Install here...** to try it. Before anything is installed, Crane shows what the signed release says: version, publisher and signing key, the program it runs and its launch options, system, size, license, what's new, other programs inside and every file. The install folder and the desktop and Start menu shortcuts are filled in and can be changed (**More...** in the library changes them later). Shortcuts follow updates and go away when the package is removed. Crane keeps each version in a `versions` folder inside it, updates stay in the same place, and removing the package leaves any files you added there.

5. In **Packages**, press **Share with a code** next to it and send the code (`pkg-...`) to anyone. They enter it under **Install with a package code**, see what the package is, and install it straight from your computer. The code works for any number of people and for later versions, while Crane is open on your computer, until you press **Stop sharing**.
6. Anyone who installed a package with its code can pass it on under that same code: tick **Share it from this computer too** before installing, or tick **Share it from this computer** under **More...** in the library later. People can then get it from them, also while the publisher is offline. Sharing follows updates once they are installed, and ends with **Stop sharing** or when the package is removed.

A code finds your computer through the meeting point, which only sees sealed messages, and the files travel directly between the two computers. The code also names your signing key, so nobody else who has it can put their own package behind it, and codes made since 0.1.8 name the package itself too. Whoever hands a package on sends the publisher's own signed listings along, and every piece, the whole download and each installed file are checked against them. A copy that differs in any way is refused and the next computer that shares the code is asked instead. The one with the newest version is asked first. Passing a package on keeps its download on that computer's disk, uses its upload, and lets the people who download from it see its internet address. It lasts as long as the publisher's signatures do: 180 days after they last published anything. It gives access to that one package, though the signed listing that comes along names your other published packages. To serve packages while your computer is off, host the `studio/repository` folder at an HTTPS address instead. A package holds up to 65,000 files and 2 GB per system. Windows also limits full paths to 260 characters, so use a short install folder for deeply nested files. Studio's **Advanced** page keeps the tools for hand-written manifests.

Each installed package has **Launch**, **Remove...** and **More...**, which holds updates, redistribution, shortcuts, the install folder, **Verify** and **Fix installation**. A program may keep settings, logs and saves next to itself: only the files that run (programs, libraries, scripts) have to be exactly what the publisher signed, and Crane won't launch a program when one of those was changed, removed or added. **Fix installation** gets a clean copy from where the package came from, puts back program files and anything missing, moves programs that don't belong to the package's `set-aside` folder, and leaves settings alone unless you tick the box to reset them too.

Packages have no fixed size limit. Everything is read and written in pieces, so memory use stays small. Publishing needs free space for one packed copy; installing needs room for the download and the unpacked files at the same time. Studio test-installs packages of up to 4 GB unpacked; for larger ones it reads and checks the contents without installing them.

## Transfer speed

Files of 1 MB or more in total travel over [QUIC](https://github.com/ngtcp2/ngtcp2) with BBR, directly between the two computers and separately encrypted. It keeps its speed over long distances and on lines that lose some data. Our copy of ngtcp2 is patched (ports/ngtcp2) to get back to full speed within a second or two of a short disturbance, such as Wi-Fi interference. If that connection can't be made or drops, the transfer carries on over the ordinary one.

Sending the same files again skips the parts the other person still has from the last delivery, as long as they receive into the same folder. Package downloads and Crane's own updates fetch up to eight parts at once and continue after an interruption.

Both people need the same version of Crane.

## Resuming an interrupted delivery

Use updated copies of Crane on both devices. After a disconnect or crash, reopen Crane on the same user profiles, create a fresh invite, join and approve the tunnel. Either person can host. A matching interrupted transfer opens **Resume previous transfer?** on the sender first. If the sender accepts, the receiver gets the same choice with the saved byte count. Both must accept. Crane checks the partial files against the source and sends the remaining bytes to the original destination. Leave the source files and destination unchanged.

**Deny** or **Cancel** discards the incomplete delivery while connected. Closing the tunnel or quitting pauses accepted resumable transfers. A mismatch during verification cancels that delivery. Send a fresh copy if verification fails. A new connection is always required and old invitation codes cannot be reused.

Crane saves transfer metadata (including local paths and a private transfer ticket) in Resume beside the profile and keeps incomplete data in .crane-part-* under the chosen destination. Keep those records private. If you abandon a transfer permanently, you can remove its incomplete folder and corresponding records with Crane closed. Completed deliveries are separate.

## How internet connections work, and the optional broker

Crane makes two kinds of automatic request. When a tunnel starts it asks Cloudflare's public STUN server (`stun:stun.cloudflare.com:3478`, the built-in default) for this computer's public address. And short codes use Crane's meeting point, a small Cloudflare Worker (`rendezvous/`) holding write-once mailboxes named after a hash of the code; what goes in is sealed with the code, so the meeting point cannot read it, and mailboxes are deleted after use or after 24 hours. No file data passes through either. Set the environment variable `CRANE_RENDEZVOUS=off` to never use the meeting point. The invite and reply codes are the WebRTC offer and answer in compact form, so after the two codes are exchanged the peers connect to each other directly (UDP hole punching) and encrypt with DTLS, checking the certificate fingerprints carried by the codes. Clear the ICE server box in File > Settings, or pass `--no-ice` to `cranectl`, to stay on the local network. Direct connections fail when both sides are behind strict (symmetric) NATs or firewalls that block UDP; then set a TURN server, e.g. `turn:user:password@your-host:3478`, on both PCs.

You do not need a broker. It is an optional self-hosted server for people who want to skip the reply step, and it sits under File > Settings > Advanced. To use one, both users must configure the same wss:// broker base URL without a trailing slash. Start CraneBroker (CraneBroker.exe on Windows) 8791 on the server and reverse-proxy WebSocket requests to 127.0.0.1:8791 with a trusted TLS certificate. Preserve /host/ and /join/ paths, allow long idle connections and limit connections and request rates. Avoid logging paths. For a local broker test only, use ws://127.0.0.1:8791. To replace the default, enter another STUN or a TURN server URI on each PC, e.g. turn:user:password@your-host:3478, when direct connections are blocked. Use temporary credentials. The broker only exchanges encrypted setup messages. It cannot relay files. Networks that block direct WebRTC may require a separate TURN server.

## Scope and limitations

This is a prototype for trusted peers. Automated tests run on one Windows machine: same-network, reply-code, slow-host and Cloudflare STUN tests pass there, but a connection between two different networks (two real NATs) has not been tested, nor relay behavior or performance. Do not expose the sample broker publicly without hardening. Avoid accepting untrusted files or using a destination writable by other users.

The architecture document describes the longer-term design. This build uses URL-safe Base64 invites, libsodium secretbox for signaling, WebRTC DTLS and one ordered reliable stream shared by file and control messages. SHA-256 is checked per file. Each direction allows one pending or active batch. Limits are 30,000 entries, 4 MiB manifest, 16 TiB declared size and 64 nested directory levels. Use NTFS for Internet-zone metadata on Windows. macOS requires a destination supporting quarantine attributes. Linux receives files with owner-only permissions and no executable bit. Links and reparse points are unsupported. Do not modify sources or destinations during a transfer. No automatic cleanup of abandoned transfers, identity verification or external security audit. Stock font coverage limits display of some filenames.

## Building from source

Run python3 build.py on macOS or Linux, or .\build.ps1 on Windows. Use a native x64 or ARM64 Python 3.9+ environment, Git, curl, CMake 3.24+ and a C++20 compiler. Windows requires Visual Studio 2022 or later with Desktop C++ and the target architecture tools. For macOS install Xcode command line tools and Homebrew. See .github/workflows/desktop.yml for Linux and macOS development packages.

The script bootstraps a pinned vcpkg checkout under deps, builds the desktop client, broker and tests under build/desktop, runs transfer and headless GUI tests, then stages just the client and notices in build/package. It writes build/Crane-<OS>-<CPU>.zip on Windows and .tar.gz elsewhere. Every build also fills releases/<os>/<cpu>/ in the project folder (and beside the built launcher) with the files and release.json the launcher and the update channel use. The optional broker is a separate server tool. GitHub Actions builds and tests each platform independently and uploads archives as workflow artifacts. It does not publish releases.

## Dependencies

Dear ImGui 1.92.9b, SDL 3.4.22, libsodium 1.0.22, nlohmann/json 3.12.0, libdatachannel 0.25.0 and ngtcp2 1.26.0. See licenses/ in the archive. MPL source and vcpkg patches are available from [libdatachannel](https://github.com/paullouisageneau/libdatachannel/tree/v0.25.0), [libjuice](https://github.com/paullouisageneau/libjuice/tree/v1.7.6) and the [pinned vcpkg ports](https://github.com/microsoft/vcpkg/tree/9818f30a97c7d9a6e00fc86708cd065773d16ec8/ports).

## Command line

`cranectl` talks to the running Crane engine for your profile, or to a headless one started with `cranectl serve`. The desktop hosts the same endpoint while it is open. Nothing runs in the background otherwise.

    cranectl status | jobs [--state S] | job ID | events [--after N] [--follow]
    cranectl host [--name N]
    cranectl join [--name N]          # the invite code is read from standard input, never from arguments
    cranectl answer                   # host: the joiner's reply code, from standard input
    cranectl approve | accept ID | decline ID | cancel ID | resume ID accept|discard | close
    cranectl offer PATH...
    cranectl host --ice stun:host:3478    # or --no-ice; the default is Cloudflare's public STUN server
    cranectl host --address 192.168.1.20  # the IPv4 for the same-network listener

Add `--json` for machine output. Decisions need `--yes` or an interactive confirmation. Without either, the command exits with code 3 and prints what it would have approved. Other exit codes: 2 usage, 4 conflict or stale revision, 5 no engine running. Use `--rev N` to act only if a job is still at revision N and `--key K` to make a retry safe.
