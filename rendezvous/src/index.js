// Crane's meeting point: a tiny mailbox so two Crane apps can swap their connection details without anyone
// pasting a reply code. It never sees anything useful: messages are encrypted by Crane with a key derived from
// the invite code, and the mailbox name is a hash of that code too. File data never passes through here; once
// the two apps have each other's details they connect directly.
//
//   PUT    /v1/<box>/<slot>          store a message (write once: a second PUT gets 409)
//   GET    /v1/<box>/<slot>?wait=N   read it, waiting up to N (max 25) seconds for it to arrive; 404 if absent
//   DELETE /v1/<box>                 close the mailbox (Crane does this once the host has the answer): its
//                                    messages are deleted and every later request gets 410, so a second person
//                                    with the same code is told at once that it was used
//
// <box> is 64 hex characters; <slot> is "offer" or "answer"; a message is at most 16 KiB. A mailbox is deleted
// 24 hours after it was created. Each mailbox is a Durable Object, so both sides see the same state at once.
//
// Rooms hold short-lived entries that can be overwritten: who in a network is online, and a device's inbox of file
// offers. Crane seals every entry (rooms are named by hashes of keys only network members hold), so this sees
// random bytes under random names.
//
//   PUT    /v1/room/<room>/<key>?ttl=S   store or replace an entry for S seconds (at most a day, default 120)
//   GET    /v1/room/<room>               every live entry: {"entries": {key: base64}}
//   DELETE /v1/room/<room>/<key>         remove one entry
//
// <room> is 64 hex characters, <key> 1 to 64; an entry is at most 8 KiB and a room holds at most 256 entries.
//
// Doors let somebody with a package code reach the Crane that shares it, without that Crane asking all day whether
// anyone is there. It keeps one idle WebSocket open, which sleeps here and uses no time until somebody knocks.
//
//   GET    /v1/door/<door>?me=ID&at=N   (WebSocket)  wait at the door. Several can: ID (16 hex characters) tells them
//                                         apart, and one with the same ID, or without any, replaces the older one. N is
//                                         how new their copy is: the highest is asked first, equals share the work
//   POST   /v1/door/<door>?not=ID,ID      knock with a sealed message of at most 4 KiB and wait up to 20 seconds for the
//                                         sealed answer, from anyone but those. The header x-crane-door says whose it is.
//                                         404 when nobody (else) waits there, 504 when no answer came
//
// Over the WebSocket each message is 16 hex characters naming the knock, then the sealed bytes, in both directions. A
// message "at:N" from whoever waits there says how new their copy is by now.
//
// Hubs push what happens as it happens. A network has one (its name is a hash only members can work out), and every
// person has an inbox, named by their public key, that anyone can write to and only the holder of that key can read.
// Everything in them is sealed by Crane. They hold short messages for 30 days for whoever is away.
//
//   GET    /v1/hub/<hub>?after=N        (WebSocket)  every message after N, then new ones, who is here, board changes
//   GET    /v1/inbox/<key>?time=T&sig=S (WebSocket)  the same for an inbox. S signs "crane-inbox\n<key>\n<T>"
//   POST   /v1/hub/<hub>, /v1/inbox/<key>            add a message of at most 16 KiB. ?keep=0: only for who is here now
//   PUT    /v1/hub/<hub>/board?over=V                replace the board (at most 1 MiB) if it is still version V, else 409
//   GET    /v1/hub/<hub>/board                       the board, its version in the header x-version
//
// The WebSocket carries JSON text. To Crane: {t:"m",n,d} a message, {t:"here",list} who is here, {t:"board",v}. From Crane:
// {here:<sealed name>} or {here:null}, {done:N} deletes an inbox's messages up to N, and "ping", answered with "pong".

const SLOTS = new Set(["offer", "answer"]);
const MAX_BYTES = 16 * 1024;
const LIFETIME_MS = 24 * 60 * 60 * 1000;
const MAX_WAIT_S = 25;
const ROOM_ENTRY_BYTES = 8 * 1024;
const ROOM_ENTRIES = 256;
const ROOM_TTL_MAX_S = 24 * 60 * 60;
const KNOCK_BYTES = 4 * 1024;
const KNOCK_WAIT_MS = 20 * 1000;
const KNOCKS_AT_ONCE = 32;
const NEXT_HOST_MS = 5 * 1000; // then the next one at the door is asked too, and the first answer counts
const HOSTS_ASKED = 4;
const DOOR_SOCKETS = 64;
const HUB_BYTES = 16 * 1024;
const HUB_ENTRIES = 500;
const HUB_SOCKETS = 300;
const HUB_KEEP_MS = 30 * 24 * 60 * 60 * 1000;
const BOARD_BYTES = 1024 * 1024;
const BOARD_KEEP_MS = 180 * 24 * 60 * 60 * 1000;
const HERE_BYTES = 1500;
const SILENT_MS = 100 * 1000;

export default {
  async fetch(request, env) {
    const url = new URL(request.url);
    const parts = url.pathname.split("/").filter(Boolean);
    if (parts.length === 0 && request.method === "GET") return text(200, "Crane meeting point. See github.com/Zero-Ideas/crane.");
    if (parts[0] === "v1" && parts[1] === "room") {
      if (!/^[0-9a-f]{64}$/.test(parts[2] || "")) return text(404, "Not found");
      if (parts.length === 4 && !/^[0-9a-f]{1,64}$/.test(parts[3])) return text(404, "Not found");
      const ok = (parts.length === 3 && request.method === "GET") ||
                 (parts.length === 4 && (request.method === "PUT" || request.method === "DELETE"));
      if (!ok) return text(parts.length > 4 ? 404 : 405, "Not found");
      return env.ROOM.get(env.ROOM.idFromName(parts[2])).fetch(request);
    }
    if (parts[0] === "v1" && parts[1] === "door") {
      if (parts.length !== 3 || !/^[0-9a-f]{64}$/.test(parts[2])) return text(404, "Not found");
      const waiting = request.method === "GET" && (request.headers.get("upgrade") || "").toLowerCase() === "websocket";
      if (!waiting && request.method !== "POST") return text(405, "Method not allowed");
      return env.DOOR.get(env.DOOR.idFromName(parts[2])).fetch(request);
    }
    if (parts[0] === "v1" && (parts[1] === "hub" || parts[1] === "inbox")) {
      if (!/^[0-9a-f]{64}$/.test(parts[2] || "")) return text(404, "Not found");
      const board = parts.length === 4 && parts[1] === "hub" && parts[3] === "board";
      if (parts.length !== 3 && !board) return text(404, "Not found");
      const waiting = request.method === "GET" && (request.headers.get("upgrade") || "").toLowerCase() === "websocket";
      if (board ? !["GET", "PUT"].includes(request.method) : !waiting && request.method !== "POST") return text(405, "Method not allowed");
      if (parts[1] === "inbox" && waiting && !(await owns(parts[2], url.searchParams))) return text(403, "That inbox is not yours");
      return env.HUB.get(env.HUB.idFromName(parts[1] + ":" + parts[2])).fetch(request);
    }
    if (parts[0] !== "v1" || !/^[0-9a-f]{64}$/.test(parts[1] || "")) return text(404, "Not found");
    if (parts.length === 3 && !SLOTS.has(parts[2])) return text(404, "Unknown slot");
    if (parts.length > 3 || (parts.length === 2 && request.method !== "DELETE")) return text(404, "Not found");
    if (!["GET", "PUT", "DELETE"].includes(request.method)) return text(405, "Method not allowed");
    const stub = env.MAILBOX.get(env.MAILBOX.idFromName(parts[1]));
    return stub.fetch(request);
  },
};

export class Mailbox {
  constructor(state) {
    this.state = state;
    this.waiters = new Map(); // slot -> [resolve]
  }

  async fetch(request) {
    const url = new URL(request.url);
    const slot = url.pathname.split("/").filter(Boolean)[2];
    if (request.method === "DELETE") {
      await this.state.storage.deleteAll();
      await this.state.storage.put("closed", true);
      await this.state.storage.setAlarm(Date.now() + LIFETIME_MS);
      for (const list of this.waiters.values()) for (const wake of list) wake();
      this.waiters.clear();
      return text(204, "");
    }
    if (await this.state.storage.get("closed")) return text(410, "This code was already used");
    if (request.method === "PUT") {
      const length = Number(request.headers.get("content-length") || "0");
      if (length > MAX_BYTES) return text(413, "Message too large");
      const body = new Uint8Array(await request.arrayBuffer());
      if (body.length === 0 || body.length > MAX_BYTES) return text(413, "Message too large or empty");
      if ((await this.state.storage.get(slot)) !== undefined) return text(409, "Already written");
      await this.state.storage.put(slot, body);
      if ((await this.state.storage.getAlarm()) === null) await this.state.storage.setAlarm(Date.now() + LIFETIME_MS);
      for (const wake of this.waiters.get(slot) || []) wake();
      this.waiters.delete(slot);
      return text(201, "");
    }
    // GET, waiting for the message if asked to.
    let found = await this.state.storage.get(slot);
    const wait = Math.min(MAX_WAIT_S, Math.max(0, Number(url.searchParams.get("wait") || "0") || 0));
    if (found === undefined && wait > 0) {
      await new Promise((resolve) => {
        const timer = setTimeout(resolve, wait * 1000);
        const list = this.waiters.get(slot) || [];
        list.push(() => { clearTimeout(timer); resolve(); });
        this.waiters.set(slot, list);
      });
      if (await this.state.storage.get("closed")) return text(410, "This code was already used");
      found = await this.state.storage.get(slot);
    }
    if (found === undefined) return text(404, "Not here yet");
    return new Response(found, { status: 200, headers: { "content-type": "application/octet-stream", "cache-control": "no-store" } });
  }

  async alarm() {
    await this.state.storage.deleteAll();
  }
}

export class Room {
  constructor(state) {
    this.state = state;
  }

  async live() {
    const now = Date.now();
    const all = await this.state.storage.list();
    const out = new Map();
    const dead = [];
    for (const [key, value] of all) {
      if (value.until <= now) dead.push(key);
      else out.set(key, value);
    }
    if (dead.length) await this.state.storage.delete(dead);
    return out;
  }

  async fetch(request) {
    const url = new URL(request.url);
    const key = url.pathname.split("/").filter(Boolean)[3];
    if (request.method === "DELETE") {
      await this.state.storage.delete(key);
      return text(204, "");
    }
    if (request.method === "PUT") {
      const length = Number(request.headers.get("content-length") || "0");
      if (length > ROOM_ENTRY_BYTES) return text(413, "Entry too large");
      const body = new Uint8Array(await request.arrayBuffer());
      if (body.length === 0 || body.length > ROOM_ENTRY_BYTES) return text(413, "Entry too large or empty");
      const ttl = Math.min(ROOM_TTL_MAX_S, Math.max(10, Number(url.searchParams.get("ttl") || "120") || 120));
      const entries = await this.live();
      if (!entries.has(key) && entries.size >= ROOM_ENTRIES) return text(507, "Room is full");
      const until = Date.now() + ttl * 1000;
      await this.state.storage.put(key, { data: body, until });
      const alarm = await this.state.storage.getAlarm();
      if (alarm === null || alarm > until) await this.state.storage.setAlarm(until);
      return text(201, "");
    }
    const entries = {};
    for (const [k, v] of await this.live()) entries[k] = base64(v.data);
    return new Response(JSON.stringify({ entries }), {
      status: 200,
      headers: { "content-type": "application/json", "cache-control": "no-store" },
    });
  }

  async alarm() {
    const left = await this.live();
    let next = null;
    for (const v of left.values()) if (next === null || v.until < next) next = v.until;
    if (next !== null) await this.state.storage.setAlarm(next);
  }
}

export class Door {
  constructor(state) {
    this.state = state;
    this.knocks = new Map(); // id -> resolve
  }

  async fetch(request) {
    if (request.method === "GET") {
      const params = new URL(request.url).searchParams;
      const me = /^[0-9a-f]{16}$/.test(params.get("me") || "") ? params.get("me") : "";
      const at = me ? Math.min(Number.MAX_SAFE_INTEGER, Math.max(0, Math.floor(Number(params.get("at"))) || 0)) : Number.MAX_SAFE_INTEGER;
      const others = [];
      for (const old of this.open()) {
        if (old.me === me) close(old.socket, 4000, "Replaced");
        else others.push(old);
      }
      if (others.length >= DOOR_SOCKETS) {
        const last = others.reduce((a, b) => (b.at < a.at ? b : a));
        if (last.at >= at) return text(503, "Enough people wait here");
        close(last.socket, 4001, "Somebody has a newer copy");
      }
      const [theirs, ours] = Object.values(new WebSocketPair());
      this.state.acceptWebSocket(ours); // hibernates: an idle door costs nothing
      ours.serializeAttachment({ me, at, since: Date.now() });
      return new Response(null, { status: 101, webSocket: theirs });
    }
    const length = Number(request.headers.get("content-length") || "0");
    if (length > KNOCK_BYTES) return text(413, "Message too large");
    const body = new Uint8Array(await request.arrayBuffer());
    if (body.length === 0 || body.length > KNOCK_BYTES) return text(413, "Message too large or empty");
    const not = new Set((new URL(request.url).searchParams.get("not") || "").split(","));
    const hosts = this.open().filter((h) => !h.me || !not.has(h.me));
    if (hosts.length === 0) return text(404, "Nobody is there");
    // Newest copy first. Equals in any order, except those that don't say: there the latest arrival is the live one.
    for (const h of hosts) h.turn = h.at > 0 && h.me ? Math.random() : -h.since;
    hosts.sort((a, b) => b.at - a.at || a.turn - b.turn);
    hosts.length = Math.min(hosts.length, HOSTS_ASKED);
    if (this.knocks.size >= KNOCKS_AT_ONCE) return text(503, "Busy");
    const id = [...crypto.getRandomValues(new Uint8Array(8))].map((b) => b.toString(16).padStart(2, "0")).join("");
    const message = new Uint8Array(16 + body.length);
    message.set(new TextEncoder().encode(id));
    message.set(body, 16);
    const answer = await new Promise((resolve) => {
      const end = Date.now() + KNOCK_WAIT_MS;
      let timer = null;
      this.knocks.set(id, (bytes, me) => { clearTimeout(timer); resolve({ bytes, me }); });
      const ask = () => {
        while (hosts.length > 0) {
          try { hosts.shift().socket.send(message); } catch { continue; }
          timer = setTimeout(ask, hosts.length > 0 ? NEXT_HOST_MS : Math.max(0, end - Date.now()));
          return;
        }
        resolve(null);
      };
      ask();
    });
    this.knocks.delete(id);
    if (!answer) return text(504, "No answer");
    return new Response(answer.bytes, { status: 200, headers: { "content-type": "application/octet-stream", "cache-control": "no-store", "x-crane-door": answer.me } });
  }

  open() {
    return this.state.getWebSockets().filter((s) => s.readyState === WebSocket.OPEN)
      .map((socket) => ({ me: "", at: Number.MAX_SAFE_INTEGER, since: 0, ...socket.deserializeAttachment(), socket }));
  }

  webSocketMessage(socket, message) {
    if (typeof message === "string" || message.byteLength > 16 + KNOCK_BYTES) return;
    const bytes = new Uint8Array(message);
    if (bytes.length <= 16) {
      const at = /^at:([0-9]{1,13})$/.exec(new TextDecoder().decode(bytes)), was = socket.deserializeAttachment();
      if (at && was && was.me) socket.serializeAttachment({ ...was, at: Number(at[1]) });
      return;
    }
    const answer = this.knocks.get(new TextDecoder().decode(bytes.subarray(0, 16)));
    if (answer) answer(bytes.slice(16), (socket.deserializeAttachment() || {}).me || "");
  }

  webSocketClose(socket, code) {
    close(socket, 1000, "");
  }

  webSocketError(socket) {
    close(socket, 1011, "");
  }
}

async function owns(key, params) {
  const time = params.get("time") || "", sig = params.get("sig") || "";
  if (!/^[0-9]{1,12}$/.test(time) || !/^[0-9a-f]{128}$/.test(sig) || Math.abs(Date.now() / 1000 - Number(time)) > 600) return false;
  const bytes = (hex) => new Uint8Array(hex.match(/../g).map((b) => parseInt(b, 16)));
  try {
    const pub = await crypto.subtle.importKey("raw", bytes(key), { name: "Ed25519" }, false, ["verify"]);
    return await crypto.subtle.verify("Ed25519", pub, bytes(sig), new TextEncoder().encode(`crane-inbox\n${key}\n${time}`));
  } catch {
    return false;
  }
}

export class Hub {
  constructor(state) {
    this.state = state;
    // Answered without waking this object, and it tells which connections are still alive.
    state.setWebSocketAutoResponse(new WebSocketRequestResponsePair("ping", "pong"));
  }

  async fetch(request) {
    const url = new URL(request.url);
    const parts = url.pathname.split("/").filter(Boolean);
    const store = this.state.storage;
    if (parts.length === 4) {
      const version = (await store.get("version")) || 0;
      if (request.method === "GET") {
        const board = await store.get("board");
        if (board === undefined) return new Response("Empty", { status: 404, headers: { "x-version": String(version) } });
        return new Response(board, { status: 200, headers: { "content-type": "application/octet-stream", "cache-control": "no-store", "x-version": String(version) } });
      }
      if (Number(request.headers.get("content-length") || "0") > 4 * BOARD_BYTES) return text(413, "Board too large");
      const body = new Uint8Array(await request.arrayBuffer());
      if (body.length === 0 || body.length > BOARD_BYTES) return text(413, "Board too large or empty");
      const now = (await store.get("version")) || 0; // read again: others may have written while the body arrived
      if (String(now) !== (url.searchParams.get("over") || "0")) return text(409, "Changed meanwhile");
      await store.put({ board: body, version: now + 1, boardUntil: Date.now() + BOARD_KEEP_MS });
      await this.plan(Date.now() + BOARD_KEEP_MS);
      this.tell({ t: "board", v: now + 1 });
      return text(201, String(now + 1));
    }
    if (request.method === "POST") {
      if (Number(request.headers.get("content-length") || "0") > HUB_BYTES) return text(413, "Message too large");
      const body = new Uint8Array(await request.arrayBuffer());
      if (body.length === 0 || body.length > HUB_BYTES) return text(413, "Message too large or empty");
      const data = base64(body);
      if (url.searchParams.get("keep") === "0") {
        this.tell({ t: "m", n: 0, d: data });
        return text(201, "0");
      }
      const held = await store.list({ prefix: "m:", limit: HUB_ENTRIES });
      if (held.size >= HUB_ENTRIES) {
        // An inbox is full until its owner reads it. A network's hub lets the oldest go.
        if (parts[1] === "inbox") return text(507, "This inbox is full");
        await store.delete(held.keys().next().value);
      }
      const n = ((await store.get("last")) || 0) + 1, until = Date.now() + HUB_KEEP_MS;
      await store.put({ last: n, ["m:" + String(n).padStart(12, "0")]: { d: data, until } });
      await this.plan(until);
      this.tell({ t: "m", n, d: data });
      return text(201, String(n));
    }
    if (this.state.getWebSockets().length >= HUB_SOCKETS) return text(503, "Too many connections");
    const [theirs, ours] = Object.values(new WebSocketPair());
    const inbox = parts[1] === "inbox";
    if (inbox) for (const old of this.state.getWebSockets()) close(old, 4000, "Replaced");
    this.state.acceptWebSocket(ours);
    ours.serializeAttachment({ inbox, here: null, since: Date.now() });
    const after = Number(url.searchParams.get("after") || "0") || 0;
    const held = await store.list({ prefix: "m:", start: "m:" + String(after + 1).padStart(12, "0") });
    for (const [key, v] of held) if (v.until > Date.now()) ours.send(JSON.stringify({ t: "m", n: Number(key.slice(2)), d: v.d }));
    ours.send(JSON.stringify({ t: "board", v: (await store.get("version")) || 0 }));
    if (!inbox) ours.send(this.present());
    return new Response(null, { status: 101, webSocket: theirs });
  }

  tell(message) {
    const line = typeof message === "string" ? message : JSON.stringify(message);
    for (const s of this.state.getWebSockets()) try { s.send(line); } catch { /* it is closing */ }
  }

  present(leaving) {
    const list = [];
    for (const s of this.state.getWebSockets()) {
      const a = s.deserializeAttachment();
      if (s === leaving || s.readyState !== WebSocket.OPEN || !a || !a.here) continue;
      const heard = this.state.getWebSocketAutoResponseTimestamp(s);
      if (Date.now() - Math.max(a.since, heard ? heard.getTime() : 0) < SILENT_MS) list.push(a.here);
    }
    return JSON.stringify({ t: "here", list });
  }

  async webSocketMessage(socket, message) {
    if (typeof message !== "string" || message.length > HERE_BYTES + 100) return;
    let m;
    try { m = JSON.parse(message); } catch { return; }
    const a = socket.deserializeAttachment();
    if (!m || !a) return;
    if (a.inbox) {
      if (!Number.isInteger(m.done) || m.done < 1) return;
      const read = await this.state.storage.list({ prefix: "m:", end: "m:" + String(m.done + 1).padStart(12, "0"), limit: 128 });
      if (read.size) await this.state.storage.delete([...read.keys()]);
      return;
    }
    if (m.here !== null && (typeof m.here !== "string" || m.here.length > HERE_BYTES)) return;
    socket.serializeAttachment({ ...a, here: m.here, since: Date.now() });
    this.tell(this.present());
  }

  webSocketClose(socket) {
    this.left(socket, 1000);
  }

  webSocketError(socket) {
    this.left(socket, 1011);
  }

  left(socket, code) {
    const a = socket.deserializeAttachment();
    close(socket, code, "");
    if (a && a.here) this.tell(this.present(socket));
  }

  async plan(when) {
    const alarm = await this.state.storage.getAlarm();
    if (alarm === null || alarm > when) await this.state.storage.setAlarm(when);
  }

  async alarm() {
    const store = this.state.storage, now = Date.now();
    let next = (await store.get("boardUntil")) || 0;
    if (next && next <= now) {
      await store.delete(["board", "boardUntil"]); // the version stays, so nobody mistakes an old one for the newest
      next = 0;
    }
    const dead = [];
    for (const [key, v] of await store.list({ prefix: "m:" })) {
      if (v.until <= now) dead.push(key);
      else if (!next || v.until < next) next = v.until;
    }
    for (let i = 0; i < dead.length; i += 128) await store.delete(dead.slice(i, i + 128));
    if (next) await store.setAlarm(next);
  }
}

function close(socket, code, why) {
  try { socket.close(code, why); } catch { /* it is gone already */ }
}

function base64(bytes) {
  let s = "";
  for (let i = 0; i < bytes.length; i += 0x8000) s += String.fromCharCode(...bytes.subarray(i, i + 0x8000));
  return btoa(s);
}

function text(status, body) {
  return new Response(status === 204 ? null : body, {
    status,
    headers: { "content-type": "text/plain; charset=utf-8", "cache-control": "no-store" },
  });
}
