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

const SLOTS = new Set(["offer", "answer"]);
const MAX_BYTES = 16 * 1024;
const LIFETIME_MS = 24 * 60 * 60 * 1000;
const MAX_WAIT_S = 25;

export default {
  async fetch(request, env) {
    const url = new URL(request.url);
    const parts = url.pathname.split("/").filter(Boolean);
    if (parts.length === 0 && request.method === "GET") return text(200, "Crane meeting point. See github.com/Zero-Ideas/crane.");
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

function text(status, body) {
  return new Response(status === 204 ? null : body, {
    status,
    headers: { "content-type": "text/plain; charset=utf-8", "cache-control": "no-store" },
  });
}
