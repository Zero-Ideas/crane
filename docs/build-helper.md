# Build Helper

A Crane package that lets other computers compile for yours. You make a network and are its admin. Computers join with a
code and take compile jobs from yours, directly from computer to computer. Windows only for now.

## Use it

1. Open Build Helper, choose **My network** and create one.
2. On each other computer, open Build Helper, choose **Networks I help** and enter the join code.
3. Approve the computer on yours. For many computers, make an invitation instead: it lets a set number in by itself.
4. **Set up builds** shows the CMake and Ninja lines to copy.

The same from a command line, for scripts:

    BuildHelper create "My builds"            prints the join code
    BuildHelper invite 30 --days 14           prints a code that lets 30 computers in
    BuildHelper join CODE --name "PC 12" --idle --percent 80 --autostart
    BuildHelper status
    BuildHelper stop
    BuildHelper --home FOLDER ...             keeps everything in that folder

## A room full of computers

Get the permission of whoever runs the computers first, and show them this section.

- No administrator rights are needed. Copy `BuildHelper.exe` and `bhcc.exe` and run the `join` line above. Nothing is
  installed outside the user's own folder (`%LOCALAPPDATA%\BuildHelper`, or `--home`). `--autostart` adds one entry to the
  user's Windows start list.
- `--idle` only helps when nobody has touched the computer for five minutes. Jobs run below normal priority.
- To remove it: `BuildHelper stop`, turn off **Start with Windows** if it was on, and delete the folder.
- The computers need outgoing HTTPS to `crane-rendezvous.crane-meet.workers.dev`, and UDP to the internet
  (`stun.cloudflare.com:3478` and the admin's computer). There is no relay: where UDP is blocked, a computer can't join.
- The compiler goes from the admin's computer to three helpers, which pass it on, so the room doesn't fetch it thirty times.
  The computers have to be covered by the compiler's licence.
- Computers that reset at every restart come back as new ones. Give the invitation room for that.

## What is sent

C and C++ compiles with `cl.exe`, one source at a time. A helper gets the source, every header it could include, and the
compiler, each file once. It preprocesses and compiles there; the preprocessed text is byte for byte what your computer
would make, so file names, line numbers, warnings and Ninja's dependencies stay right.

Compiled on your computer instead: precompiled headers, debug information (`/Zi`, `/Z7`), sources with errors, options Build
Helper doesn't know, `nvcc`, `clang-cl` and links. The launcher makes those wait for a free place, so a large `-j` is safe.

`bhcc run [--gpu] [--with FILE] [--out FILE] -- test.exe` runs a program on a helper that allows tests, and `--gpu` picks one
with an NVIDIA GPU. With no such helper it runs on your computer.

## Safety

- Jobs run in a Windows AppContainer: no network, none of the user's files, no other programs, and they end with Build Helper.
- Helpers accept compiles only, unless their owner allows tests.
- The join code finds the network; the admin's key, whose print is in the code, proves who the admin is. Each helper has its
  own key. Being a member is not enough to pose as either.
- A helper sees the source it compiles, and what it sends back is linked into your program. Only let in computers you trust.
- Keys and codes are stored encrypted for the Windows user.

## How it is made

`buildhelper/`: `compile` (reading a command, finding headers, the two steps), `sandbox` (the box), `store` (files by content,
and trees of links), `wire` (the connection and the door), `work` (helping), `boss` (the queue and the network), `node` (the
background program), `launch` (`bhcc`), `app` (window and command line). `tests/build_helper.py` runs whole networks on one
computer.
