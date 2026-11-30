# The web API over WebSocket: /ws

The Pi engine's live API for a web app served from the card (`/next`) and, later, a desktop editor. One WebSocket
instead of polling: the Sidecar pushes what changed, the client sends commands as requests with ids. The status page
(`pi/engine/www/index.html`) and every HTTP endpoint stay as they are; `/ws` sits beside them.

On the generic engine (port plan S8i, decided 2026-11-28) the transport is the voice line's (upstream 86a5d2e), its voice
topics are cut, and the topics are either **one per Pi** (`status`, `log`, `boxes`) or **one per box slot** (`box@S`,
`clock@S`), the same for slot 0 and slot 1. A command can name its box (`payload.box`).

Code: `pi/engine/ws_frame.h` (handshake, frames), `pi/engine/ws_json.h` (reading the client's JSON),
`pi/engine/ws_session.h` (the protocol below), `pi/engine/ws_topics.h` (the `clock@S` and `log` payloads),
`pi/engine/web_cmd.h` (which commands the web may send, shared with `POST /cmd`), `pi/engine/web_ws.{h,cpp}` (the socket
loop), `CWebServer::UpgradeConnection` / `WsBuild` / `WsCommand` in `pi/engine/web.cpp`, `CKernel::WebBox` in
`pi/engine/kernel.cpp` with `bridge::box_list_json` / `box_json` / `clock_json` (the per-box payloads),
`pi/circle/circle-http-ws.patch` (Circle: the hook in the HTTP daemon and the socket's send-queue size). Tests:
`pi/engine/tests/test_ws.cpp` (`make -C pi/engine/tests`).

## Connection

- `GET /ws` with `Upgrade: websocket`, `Sec-WebSocket-Version: 13` and a valid `Sec-WebSocket-Key` (RFC 6455). The answer
  is `101 Switching Protocols`; no subprotocol and no extension (no compression) are negotiated.
- Refusals are plain HTTP, no body, the connection closed (each logs one `ws: refused` line with the reason):
  `503` the web UI is off (SIDECAR MENU > WEB UI) or `MaxWs` (4) connections are open; `400` a bad Upgrade or key;
  `426` another version; `403` the strict same-origin check failed.
- **Same origin, strict:** `Host` must be one of the Pi's names (`<hostname>.local`, its IP) and `Origin` (else
  `Referer`) `http://<that host>`, as for `POST /midibridge/set`. A browser always sends `Origin` on a WebSocket, and a
  WebSocket is not covered by the browser's same-origin policy, so without this any site the owner visits could open
  one to `sidecar.local`. A non-browser client (the Tauri app's Rust side, a test tool) sends the Pi's own origin.
- Limits: at most 4 connections (`CWebServer::MaxWs`), counted apart from the 4 HTTP workers (`MaxWorkers`), so the
  old page keeps its connections; each connection is one Circle task on core 0, the HTTP worker's own.
- Frames: text only (binary closes with 1003), masked (RFC), a message up to 4096 bytes (fragments allowed, ping/pong/close
  between them; more closes with 1009), valid UTF-8 (1007). The server's frames are not fragmented.
- Keepalive: the server pings when it sent nothing for 15 s; nothing at all from the client for 45 s closes with 1001
  ("idle"). Browsers answer pings by themselves. The client also sends an application `ping` request when it heard
  nothing for 15 s and reconnects after 30 s of silence.
- The web UI switched off while connected: closed with 1001.

## The Circle patch

`pi/circle/circle-http-ws.patch`, applied by `build.sh` after `circle-http-case.patch` (marker `circle-http-ws` in
`httpdaemon.h`; `lib/net` is rebuilt as before):

- `CHTTPDaemon` keeps the `Upgrade`, `Sec-WebSocket-Key` and `Sec-WebSocket-Version` headers and, for a GET with an
  `Upgrade` header, calls the new virtual `UpgradeConnection (path, socket)` before `GetContent`. TRUE: the derived
  class served the connection (in the worker's task) and deleted the socket. The default returns FALSE, so every other
  request is served exactly as before.
- `CSocket::GetBytesQueued ()` (through `CTransportLayer` and a virtual `CNetConnection::GetBytesQueued`, which
  `CTCPConnection` answers from its TX queue): the backpressure measure above. Only lib/net derives from
  `CNetConnection`, and lib/net is rebuilt with the patch.

`web.cpp` overrides `UpgradeConnection` and `web_ws.cpp` calls `GetBytesQueued`, so a tree without the patch does not
build (as with `circle-http-auth.patch`).

## Auth

The pairing code's session token (`paircode.h`, docs/pi-engine.md "Pairing code"), the same token the old page sends
in `X-Sidecar-Auth`. A browser cannot set a header on a WebSocket, and a token in the URL would land in history, proxy
logs and `Referer`s, so it goes in the first request after the hello:

```json
{"type":"auth","id":1,"payload":{"token":"<32 hex>"}}
```

The client gets the token over HTTP as the old page does: `POST /pair` with the code once (keeping the client id and
secret in `localStorage`, under the old page's keys), `POST /pair/resume` at each load. Without a token the connection
still works for what `/status` shows (that endpoint is open too); `cmd` answers 401 with `"pair":true`. The token is
checked again at every command, so a session unpaired elsewhere (forget, revoke all, a reboot) stops at once. Five
wrong tokens close the connection (1008). The token is kept in the connection's memory only, wiped when it ends, never
echoed or logged.

## Envelope

JSON text messages. Every client request has a `type` and a positive integer `id`; its answer is a `reply` with the
same `id`. A `payload` is an object.

| from | type | members | what |
|---|---|---|---|
| server | `hello` | `payload` | first message: see Versioning |
| server | `reply` | `id`, `ok`, `payload` or `error` | the answer to a request |
| server | `pub` | `topic`, [`box`,] `seq`, `payload` | a topic's current state; `box`: a per-box topic's slot |
| server | `error` | `error` | a message that had no usable `id` |
| client | `auth` | `id`, `payload.token` | see Auth |
| client | `sub` | `id`, `payload.topics` [, `payload.ms`] | subscribe; `ms` = the push interval, clamped to each topic's range (default: the topic's) |
| client | `unsub` | `id` [, `payload.topics`] | unsubscribe (no list: all) |
| client | `cmd` | `id`, `payload.c` [, `payload.box`] | one console command (below); `box`: the slot it is for |
| client | `ping` | `id` | `reply` with `payload.t` (the connection's ms clock) |
| client | `ack` | `seq` | flow control (below); no `id`, no reply |

`error` is `{"code":N,"msg":"..."}` with HTTP-like codes: 400 malformed, 401 not paired (`"pair":true`), 403 refused
command, 404 unknown type, 429 too many requests, 500 the server's own fault. Ten malformed messages close the
connection (1008). Requests are limited to a burst of 20, then 20 a second (429 beyond; `ack` is not counted).

`sub`'s reply: `{"topics":[served instances],"later":[reserved names not served yet],"unknown":[...],"denied":[outside
this connection's scope],"ms":N}`; `unsub`'s has no `denied`.

## Topics

| topic | one per | payload | pushed |
|---|---|---|---|
| `status` | Pi | exactly what `GET /status` answers (the same function, `CWebServer::StatusJson`) | when it differs from the last push, at most every `ms` (250..10000, default 1000); unchanged for 10 s: sent anyway |
| `log` | Pi | `{"from":N,"to":M,"gap":bool,"text":"..."}`: the console log's new bytes, as `GET /log` | when there are new bytes, at most every `ms` (250..10000, default 500), up to 8 KB a push |
| `boxes` | Pi | `{"slots":[{"slot","box","name","uid","label","folder"} or null, ...]}`: which box holds each slot | when it changed, at most every `ms` (250..10000, default 1000) |
| `box@S` | box slot | slot S's `/status` `boxes` entry (the same function, `bridge::box_json`): its box, folder, stream, base, transport, MIDI bridge, clock, screen, store, lock sets, route, DSP and processor slots | when it changed, at most every `ms` (250..10000, default 1000) |
| `clock@S` | box slot | `{"tracks","transport","pattern","bpm10","ticks"}`: slot S's own clock (core/clock); transport 0 stop, 1 play, 2 pause | when it moved, at most every `ms` (33..1000, default 100) |
| `mods@S` | box slot | `{"slot":S,"mods":[{"name","url","sha","bytes","owner"}]}`: the web bundles slot S's mods shipped this session (core/webmods, S8j); `url` is the page, `/next/mods/<name>/` | when it changed, at most every `ms` (250..10000, default 1000) |

- **Per-box names.** A per-box topic is `<topic>@<slot>` (`box@0`, `clock@1`), slots 0 and 1 (`"slots":2` in the hello).
  In a `sub` or `unsub` the bare name (`clock`) means every slot, and the reply lists each instance. An `@` on a topic
  that is one per Pi, a slot out of range, or anything after the slot is `unknown`.
- **Slots, not boxes.** A slot is the attach order (core/device/device.h); the box in it is in `boxes` (type, UID, folder),
  so two boxes of one type are told apart by UID. When a slot's box changes, its `box@S` push shows the new one.
- **Each instance is its own.** It has its own interval and its own changed-only test (the `seq` is the connection's); a change in one
  slot never pushes the other slot's instance. The window of 4 is shared by all topics and slots.
- **Pushes name their slot.** A per-box `pub` carries `"box":S` next to `topic`:
  `{"type":"pub","topic":"clock@1","box":1,"seq":7,"payload":{...}}`.
- Each topic's range is in the hello (`"rates":{"clock":[33,100],...}`, fastest and default, by the bare name), and the
  hello's `topics` lists every instance this build serves. `log` is open, as `GET /log` is; a new subscriber gets the
  last 8 KB first, and `gap` says bytes were lost (the 64 KB ring overwrote them).
- Reserved for later (a `sub` lists them under `later`): none now (`mods`, reserved by S8i, is served since S8j).

A command taken by the Sidecar (from any connection, or `POST /cmd`) pushes `status` early: 40 ms after it, and once
more 250 ms after that (each only if it changed), so a page shows its own click without waiting for the interval.

### Scope (for S8j)

`wsproto::Host::allow (param, topic, box)` (`ws_pi::TDevice::Allow` on the Pi) decides per connection which topics it may
see: `box` is the slot, -1 for a topic that is one per Pi. A `sub` to an instance it refuses is answered under `denied`,
and nothing is built or pushed for it. `0` (the plain `/ws`) allows every topic.

A mod's page (S8j, core/webmods: served at `/next/mods/<name>/`) opens **`/ws/mods/<name>[/<slot>]`**: the path form,
because Circle hands `UpgradeConnection` the path without its query. The upgrade looks the mod up in the boxes' lists
(`webmods::scope_of`): no box lists it, or two do and no slot is given, is a 404. The connection is then scoped to the
owner that shipped the bundle on that slot: it sees that slot's per-box topics only (`mods@S`, `box@S`, `clock@S`; never
`status`, `log` or `boxes`, which show every box), and its `cmd`s are refused ("a mod's page sends no console commands").
The scope is fixed at the upgrade; a box's HELLO that empties its list does not close a connection already open.

## Commands

`{"type":"cmd","id":7,"payload":{"c":"clock"}}` runs the serial console's parser, as `POST /cmd` does
(`CConsole::Command`), logged as `command :clock (ws)` (`wifi=join:` redacted).

- **Per box.** `{"type":"cmd","id":8,"payload":{"c":"clock","box":1}}` runs `box=1:clock`: the console's box selector
  (core/device/device.h `box_prefix`), so the command reaches slot 1's own state whichever box is the base. `box` is 0
  or 1 (else 400); a `c` that already starts with `box=` together with `payload.box` is a 400 ("given twice"). Without
  `box` the command is the base box's, as on the console. The refusals are `POST /cmd`'s
(`web_cmd.h`, one list for both, `POST /cmd` now calls it too): `midibridge=`, `usbmidi=`, `osupdate=`,
`link=tcp:<host>` while usbmidi=os: is on, `wdtest`, an empty command; a `box=S:` prefix is judged by the command
after it. A `/ws` message counts as a POST body (`wifi=` allowed), and the upgrade passed the strict
same-origin check, so `usbmode=overbridge` is taken as from the page. Commands answer `{}` when taken; their effect
shows in the next status push (and the log), as on the old page. At most 199 bytes.

## Push rates and backpressure

Circle's TCP send with `MSG_DONTWAIT` never refuses: it queues whatever it is given. So the server bounds what it
sends itself:

- every `pub` has a `seq` (1, 2, ... per connection); the client sends `{"type":"ack","seq":N}` once it has handled
  push N (the web client does this after the handlers ran);
- at most 4 pushes may be unacked (`window` in the hello); while the window is full nothing is built or sent, and when
  it opens the topic's **newest** state goes out: older states are never queued (coalesced; counted, and logged in the
  `ws: closed` line);
- a client can ack without reading (a tool, not a browser), so the server also reads its TCP send queue
  (`CSocket::GetBytesQueued`, from `circle-http-ws.patch`: bytes sent and not acknowledged, plus unsent): above 48 KB no
  push is built (it waits like a full window), and a frame that would take it past 128 KB drops the connection
  (logged as a policy close, 1008);
- so a stalled client costs the Pi one open socket and at most 128 KB of queue, and building a push (the expensive
  part on core 0) only happens when the client can take it;
- pings from the client are charged to the same request bucket (a pong costs a send): a ping flood closes with 1008;
- replies are not windowed; the rate limit bounds them.

A topic is built at most every `ms` per connection; an unchanged one (FNV-1a of the payload) is not sent. With two
clients at the default 1 s that is two `/status` builds a second, as the old page's polling costs today.

## Versioning

The server's first message:

```json
{"type":"hello","payload":{"proto":2,"server":"sidecar","version":"0.5.0-dev",
 "topics":["status","log","boxes","box@0","box@1","clock@0","clock@1","mods@0","mods@1"],"later":[],"slots":2,
 "perBox":["box","clock","mods"],"caps":["auth","sub","unsub","cmd","ping","ack"],"auth":"token","window":4,"maxMsg":4096,
 "minMs":250,"maxMs":10000,"rates":{"status":[250,1000],"log":[250,500],"boxes":[250,1000],"box":[250,1000],"clock":[33,100],
 "mods":[250,1000]}}}
```

- `proto` 2 is the generic engine's (per-box topics, `payload.box`); the voice line's web app speaks 1 and stops with
  "incompatible" instead of misreading the topics.
- `proto` is the major: a change that an old client would misread (a renamed member, another meaning) raises it, and
  a client refuses a major it does not know (the web client stops and shows "incompatible", no reconnect loop).
- Additions within a major are announced, not versioned: new topics appear in `topics`, new request types in `caps`,
  new members in payloads are ignored by old clients. A client checks `topics` / `caps` before relying on one (the
  Tauri app especially, as it may meet older firmware).

## Serving the web app from the Pi: /next

From the card: `GET /next/<file>` reads `SD:/.sidecar/www-next/<file>` (`pi/engine/webnext_path.h`; `/next` and `/next/`
are `index.html`), one folder per Pi. No kernel growth, and an app update needs no kernel. The status page at `/` stays
as it is (no redirect to `/next`).

- The `.gz` sibling is sent when there is one (`Content-Encoding: gzip`), else the file itself.
- `/next/assets/*` (Vite's hashed names) are cached for good (`immutable`); everything else is `no-cache`, so a new
  build shows on the next load.
- Names: `A-Z a-z 0-9 - _ . /` only, no part starting with a dot, 120 characters at most; anything else is 404. A file
  larger than the answer buffer (192 KB) is a 500 and a log line. `/fs` cannot reach `/.sidecar`; the only way in over
  the network is the SD file port (7310, paired like a kernel install): `PUT www-next/<path>` (below).
- `/next/mods` and everything under `/next/mods/` are not this folder (404 here): the mods' web bundles are served
  there (port plan S8j, from `/.sidecar/www-mods/<name>/`).
- `/next` is in the open set (`web.cpp` `Open`): it is static and holds nothing of the device. `/ws` is reached from
  `/next/` on the same origin. An app uses hash routes (`/next/#/x`), so the Pi needs no fallback to `index.html`.

Over the network (the USB-C cable, Ethernet or Wi-Fi; the same port and pairing as a kernel install):

```
SIDECAR_HOST=<the Sidecar> uv run --with pyserial python pi/circle/sdboot.py web <the app's dist folder>
```

Every file of the folder goes to `.sidecar/www-next/<path>` (`PUT www-next/<path>`, sdfiles.h: the folders made, each
file read back and checked, the old one replaced), with a `.gz` beside each text file, the page itself last. Old hashed
assets stay on the card (small). The voice line's `web-next/` app is not in this tree: it speaks proto 1 and its topics
are the voice engine's.
