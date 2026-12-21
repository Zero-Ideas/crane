# Crane desktop interaction plan

Keep stock ImGui components and the two existing chrome rows. Each screen answers who is connected, what is queued, and what is moving. File actions stay usable offline.

    v  Crane                                                  _  []  X
    File   Tunnel   View   Help
    Display name [Guest         ]   Local network       [x] Always on top
    + Host a tunnel ----------------+ + Join a tunnel -----------------+
    | Your join code                | | Peer join code                 |
    | [Create code]                 | | [Paste a code here       ]     |
    |                               | | [Paste] [Join]                 |
    +-------------------------------+ +--------------------------------+
    Send queue                           [Add files] [Add folder] [Clear]
    [Drop multiple files and folders anywhere here                      ]
    0 selected                                                    [Send]
    Received                                                [Open Cache]

- A host sees a dedicated read-only code box, Copy, and a separate network address. The share code contains the route and random secret. A guest pastes one code. Accept older address#secret invites. Private codes are single-use. Joining and hosting are mutually exclusive.
- On approval show the peer name and Allow or Deny. When paired, replace both panels with peer, transport, and Close tunnel. No live secret remains on screen.
- During transfer show Sending and Receiving side by side. Give each its own state, percentage bar, byte totals, speed, item and cancel action. Show a pending offer before any writes. Mark completion only after verification. Keep both receipts visible for short transfers.
- Drop anywhere in the client area, including the menu. Append mixed file and folder selections without repeating exact paths. Never auto-send. Let people remove a selection, add more or clear the queue while offline.
- Always on top defaults on. Save the user's preference locally and apply immediately. Run as the launching user. No privileged services, firewall changes or installation.
- On narrow windows stack the panels and allow vertical scrolling. Keep File > Open Cache available. F11 toggles fullscreen.
