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
//   GET    /v1/door/<door>   (WebSocket)  wait at the door. A newer visitor replaces an older one
//   POST   /v1/door/<door>                knock with a sealed message of at most 4 KiB and wait up to 20 seconds for the
//                                         sealed answer; 404 when nobody waits there, 504 when no answer came
//
// Over the WebSocket each message is 16 hex characters naming the knock, then the sealed bytes, in both directions.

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
      const [theirs, ours] = Object.values(new WebSocketPair());
      for (const old of this.state.getWebSockets()) close(old, 4000, "Replaced");
      this.state.acceptWebSocket(ours); // hibernates: an idle door costs nothing
      return new Response(null, { status: 101, webSocket: theirs });
    }
    const length = Number(request.headers.get("content-length") || "0");
    if (length > KNOCK_BYTES) return text(413, "Message too large");
    const body = new Uint8Array(await request.arrayBuffer());
    if (body.length === 0 || body.length > KNOCK_BYTES) return text(413, "Message too large or empty");
    const host = this.state.getWebSockets().find((s) => s.readyState === WebSocket.OPEN);
    if (!host) return text(404, "Nobody is there");
    if (this.knocks.size >= KNOCKS_AT_ONCE) return text(503, "Busy");
    const id = [...crypto.getRandomValues(new Uint8Array(8))].map((b) => b.toString(16).padStart(2, "0")).join("");
    const message = new Uint8Array(16 + body.length);
    message.set(new TextEncoder().encode(id));
    message.set(body, 16);
    const answer = await new Promise((resolve) => {
      const timer = setTimeout(() => resolve(null), KNOCK_WAIT_MS);
      this.knocks.set(id, (bytes) => { clearTimeout(timer); resolve(bytes); });
      try { host.send(message); } catch { clearTimeout(timer); resolve(null); }
    });
    this.knocks.delete(id);
    if (!answer) return text(504, "No answer");
    return new Response(answer, { status: 200, headers: { "content-type": "application/octet-stream", "cache-control": "no-store" } });
  }

  webSocketMessage(socket, message) {
    if (typeof message === "string" || message.byteLength <= 16 || message.byteLength > 16 + KNOCK_BYTES) return;
    const bytes = new Uint8Array(message);
    const answer = this.knocks.get(new TextDecoder().decode(bytes.subarray(0, 16)));
    if (answer) answer(bytes.slice(16));
  }

  webSocketClose(socket, code) {
    close(socket, 1000, "");
  }

  webSocketError(socket) {
    close(socket, 1011, "");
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
