# API Protocol

`pj_bridge` uses a single WebSocket port (default 9090). Text frames carry JSON API requests/responses; binary frames carry ZSTD-compressed aggregated message data.

## Request IDs and Protocol Version

All requests may include an optional `"id"` field (string). All responses include:
- `"protocol_version": 1` - Always present
- `"id"` - Echoed if provided in request

Example:
```json
// Request
{"command": "heartbeat", "id": "req-42"}

// Response
{"status": "ok", "id": "req-42", "protocol_version": 1}
```

## Communication Overview

The diagram below shows the typical client-server interaction:

1. **Connection**: Client connects via WebSocket
2. **Discovery**: Client queries available topics
3. **Subscription**: Client subscribes to topics of interest, receives schemas
4. **Data streaming**: Server pushes aggregated binary data at 50 Hz
5. **Heartbeat**: Client sends periodic heartbeats to maintain the session

```mermaid
sequenceDiagram
    participant C as Client
    participant S as Server
    participant R as ROS2

    C->>S: WebSocket Connect
    activate S
    S-->>C: Connection Established

    Note over C,S: Discovery Phase (Text Frames)
    C->>S: {"command": "get_topics"}
    S->>R: Query topic graph
    R-->>S: Topic list
    S-->>C: {"status": "success", "topics": [...], "protocol_version": 1}

    Note over C,S: Subscription Phase (Text Frames)
    C->>S: {"command": "subscribe", "topics": [...]}
    S->>R: Create GenericSubscription
    S-->>C: {"status": "success", "schemas": {...}, "protocol_version": 1}

    Note over C,S: Data Streaming (Binary Frames)
    loop Every 20ms (50 Hz)
        R-->>S: New messages arrive
        S->>S: Buffer & aggregate
        S-->>C: ZSTD-compressed binary frame
    end

    Note over C,S: Session Maintenance
    loop Every ~1 second
        C->>S: {"command": "heartbeat"}
        S-->>C: {"status": "ok", "protocol_version": 1}
    end

    Note over C,S: Timeout after 10s without heartbeat
    C--xS: Disconnect / Timeout
    S->>R: Cleanup subscriptions
    deactivate S
```

### Connection limits

- Requests are small JSON text messages: one larger than 1 MiB closes the
  connection with close code 1009 (message too big), without a reply.
- At most 128 connections are served at once, counting connections still in
  the TLS or WebSocket handshake; a further one is closed at once.
- Messages larger than 64 KiB are sent as several WebSocket fragments (one
  message to the client), so the server answers a Ping between two fragments
  instead of after a whole point cloud. permessage-deflate is declined:
  binary frames are already ZSTD-compressed.

## Get Topics

Discover available ROS2 topics.

If a `topic_whitelist` is configured on the server, topics whose name does not
fully match any whitelist pattern are omitted from the response entirely (see
[Topic Whitelist](#topic-whitelist) below).

**Request:**
```json
{"command": "get_topics", "id": "gt1"}
```

**Response:**
```json
{
  "status": "success",
  "id": "gt1",
  "protocol_version": 1,
  "topics": [
    {"name": "/topic_name", "type": "package_name/msg/MessageType"}
  ]
}
```

### Server identity and capabilities (`server`)

Every `get_topics` response carries a `server` object:

```json
{"server": {"name": "pj_bridge", "version": "1.0.0",
            "capabilities": ["include_schemas", "latched_badge",
                             "latched_replay", "topics_changed",
                             "per_topic_rate_limit", "size_class_frames"]}}
```

Compatibility policy for clients:

- **`protocol_version` is the only hard gate.** A client that receives a
  `protocol_version` above what it speaks should stop and tell the user to
  upgrade (breaking changes bump it; additive changes never do).
- **Feature-detect by capability NAME, never by comparing `version`.** A
  missing capability degrades that one feature (ideally with a precise
  warning, e.g. "no `include_schemas`: topic classification degraded").
  `version` is for humans and bug reports.
- A response without a `server` object is a pre-capability server: treat
  every capability above as absent.

### Requesting schemas up front (`include_schemas`)

By default `get_topics` returns only `name` + `type` per topic; schemas are
delivered lazily on `subscribe`. A client that needs to classify topics before
subscribing (e.g. by message type *and* schema) can set the optional
`include_schemas` boolean to `true`:

```json
{"command": "get_topics", "id": "gt1", "include_schemas": true}
```

Each topic entry then additionally carries the same `encoding` and
`definition` fields the [subscribe](#subscribe) response uses for schemas:

```json
{
  "status": "success",
  "id": "gt1",
  "protocol_version": 1,
  "topics": [
    {"name": "/topic_name", "type": "package_name/msg/MessageType",
     "encoding": "ros2msg", "definition": "message definition text"}
  ]
}
```

- `encoding` is the backend's schema encoding (`"ros2msg"` for ROS2,
  `"omgidl"` for DDS).
- The flag is purely additive: omitting it (or setting it to `false`) yields
  the byte-for-byte name+type-only response above, so old and new clients
  interoperate with old and new servers without a protocol bump.
- **Per-topic schema failure never drops a topic.** If a topic's schema cannot
  be extracted, that entry is still listed with `name` + `type` only (no
  `encoding`/`definition`); the server logs a warning and continues. Clients
  must therefore treat the schema fields as optional even when they asked for
  them.

### Latched (transient-local) topics

Some topics publish a retained sample that late subscribers depend on —
`/tf_static` (typically ONE message per session, carrying the robot's static
geometry), `/map`, and similar. Two protocol guarantees make these safe under
per-topic, subscribe-on-demand clients, where **every** subscriber is a late
subscriber by construction:

1. **Latched replay (server MUST).** Immediately after a `subscribe` (or
   `resume`) response that adds a transient-local topic, and before any live
   data for it, the server sends the topic's retained sample(s) as a normal
   binary data frame. The reply ordering matters: the response carries the
   schema, so the client can always decode the replayed frame.
2. **The `latched` badge (server SHOULD).** When the server *knows* a topic is
   transient-local — the ROS2 backend queries the discovered publishers'
   durability QoS, without subscribing — the topic's entry in `get_topics`
   responses and `topics_changed.added` carries `"latched": true`:

```json
{"name": "/tf_static", "type": "tf2_msgs/msg/TFMessage", "latched": true}
```

   The key is **absent** otherwise: absent means "not latched, or unknown" —
   backends without discovery-time QoS knowledge stay silent rather than
   claiming `false`. The badge is independent of `include_schemas` and is
   informational (UI, diagnostics); correctness relies only on guarantee 1.
   As everywhere in this protocol, clients must ignore unknown fields.

## Topic Whitelist

The server can be configured with a list of regex patterns restricting which
topics are visible and subscribable, mirroring foxglove_bridge's
`topic_whitelist` option:

- **ROS2**: string-array parameter `topic_whitelist`, default `[".*"]` (match everything).
- **FastDDS / RTI**: repeatable CLI flag `--topic-whitelist`, default `.*`.

Matching uses **full-match** ECMAScript regex semantics (`std::regex_match`,
not a substring/prefix search): a pattern must match the *entire* topic name.
For example, pattern `/cam` does **not** match `/camera`, but `/camera.*`
matches `/camera` and `/camera/image`. A topic is allowed if it fully matches
**any** configured pattern. An empty pattern list (or the default `.*`)
matches every topic.

Non-whitelisted topics are excluded from `get_topics` responses, and
`subscribe` requests targeting them fail per-topic with reason
`"Topic not whitelisted"` (see below).

## QoS Depth Heuristics (ROS2 only)

When creating a subscription, the ROS2 backend picks a KEEP_LAST history
depth by summing the history depth every discovered publisher on the topic
offers (so a burst from every publisher still fits in the subscription
queue), then clamping the total to a configurable range — the same heuristic
`foxglove_bridge`'s `determineQoS()` uses:

- **ROS2**: int parameters `min_qos_depth` (default `10`) and `max_qos_depth`
  (default `100`).

A publisher that reports depth `0` (KEEP_ALL, or an RMW such as
`rmw_fastrtps_cpp` that does not propagate history depth through discovery)
counts as `100` — the historical default — rather than `0`, so unknown
depths never shrink the queue. If no publishers are discovered yet, the
depth likewise defaults to `min(100, max_qos_depth)`. Both values must be
`>= 0` and `min_qos_depth <= max_qos_depth`; the server refuses to start
otherwise. This is independent of
the subscription's reliability/durability, which is separately adapted to
match what the discovered publishers offer (a RELIABLE subscription still
switches to BEST_EFFORT if any publisher is BEST_EFFORT, and to
TRANSIENT_LOCAL only if every publisher offers it). With no publisher
discovered yet, the subscription is BEST_EFFORT, which matches either kind
when one appears. If a BEST_EFFORT publisher appears on a topic already
subscribed as RELIABLE, the subscription is re-created as BEST_EFFORT.

`min_qos_depth` defaults to `10` (rather than `1`) so the ingest poll
interval below can't overflow a shallow reader between polls.

## Ingest Poll Interval (ROS2 only)

The ROS2 backend's ingest executor (the one running subscription callbacks)
polls via `spin_some()` on a timer instead of blocking in `spin()`: `rclcpp`
rebuilds its whole wait set — O(subscriptions) — on every wait cycle, which
with `spin()` means one rebuild per received message. Polling amortizes one
rebuild over every message that arrived in the poll interval; subscription
callbacks drain their DDS reader on each poll, so nothing is lost as long as
the reader depth (`min_qos_depth`) covers a burst.

- **ROS2**: double parameter `ingest_poll_interval_ms` (default `5.0`,
  milliseconds). `0` reverts to a blocking `spin()`. Must be `>= 0`; the
  server refuses to start otherwise.

Publish/request/session-timeout timers run on their own executor thread so a
long publish (zstd-compression) cycle never delays ingest.

## Subscribe

Subscribe to one or more topics. **Breaking change:** Subscribe now uses an additive model - it only adds topics without removing existing subscriptions. Use the `unsubscribe` command to remove topics.

If the server has a `topic_whitelist` configured, requests for topics that
don't fully match any whitelist pattern fail with reason
`"Topic not whitelisted"` — same failure shape as a nonexistent topic (see
[Topic Whitelist](#topic-whitelist)). If every requested topic is rejected
this way, the response is `status: "error"` with
`error_code: "ALL_SUBSCRIPTIONS_FAILED"`.

Each topic in the array can be either a plain string or an object with a `max_rate_hz` field for per-topic rate limiting. Both formats can be mixed in the same request.

When `max_rate_hz` is set, the server decimates messages for that topic, sending at most one message per rate interval (the first eligible buffered message). An explicit value of `0` means unlimited (all messages forwarded). A plain string leaves the rate unspecified: new subscriptions default to unlimited, and re-subscribing to an already-subscribed topic with a plain string preserves its previously configured rate limit.

Rates are clamped server-side to the representable range `[0.001, 1000000]` Hz (values below 0.001 are raised to 0.001; values above 1e6 are lowered to 1e6). The effective rate is echoed in `rate_limits`.

**Request (string-only, backward compatible):**
```json
{
  "command": "subscribe",
  "id": "s1",
  "topics": ["/topic1", "/topic2"]
}
```

**Request (mixed format with rate limiting):**
```json
{
  "command": "subscribe",
  "id": "s2",
  "topics": [
    "/topic_unlimited",
    {"name": "/topic_limited", "max_rate_hz": 10.0}
  ]
}
```

**Response (success):**
```json
{
  "status": "success",
  "id": "s1",
  "protocol_version": 1,
  "schemas": {
    "/topic_unlimited": {"encoding": "ros2msg", "definition": "message definition text"},
    "/topic_limited": {"encoding": "ros2msg", "definition": "message definition text"}
  },
  "rate_limits": {
    "/topic_limited": 10.0
  }
}
```

The `rate_limits` field is only present when at least one topic has a non-zero rate limit. It maps topic names to their configured `max_rate_hz`.

**Response (partial success):**
```json
{
  "status": "partial_success",
  "id": "s1",
  "protocol_version": 1,
  "message": "Some subscriptions failed",
  "schemas": {"/topic1": {"encoding": "ros2msg", "definition": "..."}},
  "failures": [
    {"topic": "/topic2", "reason": "Topic does not exist"}
  ]
}
```

## Latched topics (transient_local)

*ROS2 backend only, for now.*

When a topic's publishers all offer `TRANSIENT_LOCAL` durability (e.g.
`/tf_static`, `/robot_description`), the bridge treats it as **latched**. A
brand-new subscription receives the publisher's retained sample directly
from DDS, but the bridge's underlying middleware subscription is shared and
reference-counted across clients — a client subscribing to a topic that
another client is *already* subscribed to does not create a new DDS
subscription, so it would otherwise have to wait for the next publish (which,
for a latched topic like `/tf_static`, may never come).

To cover this case, the bridge retains the most recent message for each
latched topic outside the normal 1-second message buffer. Immediately after
a successful `subscribe` response, the server sends one extra binary frame
per newly-subscribed latched topic containing just that retained message —
same [Binary Message Format](#binary-message-format) as regular aggregated
frames, just with a single message and the original (possibly "stale")
timestamp from when it was received. No client-side handling is required
beyond decoding it like any other binary frame.

Only the single newest sample per latched topic is retained (bounded memory
use), and only for topics that have had at least one subscriber — the
first subscriber's DDS-native delivery is what seeds the retained copy for
later subscribers. When the last subscriber of a latched topic leaves
(unsubscribe, pause, or disconnect), the retained sample is discarded along
with the underlying subscription: the next subscriber gets the current
sample from DDS redelivery, never a stale copy.

Replay also happens on `resume` for latched topics whose subscription
reference is re-acquired at that point (i.e. topics that were subscribed
while the client was paused): the replay frame is delivered right after the
resume response, exactly like the post-subscribe case.

No replay frame is sent when the retained message is still pending in the
regular aggregation buffer — in that case the next aggregated frame delivers
it to the new subscriber anyway, and a replay would duplicate it. Replay
frames intentionally bypass per-topic rate limiting (`max_rate_hz`) and are
not counted in the server's publish statistics. They are, however, subject
to the same [slow-client backpressure](#slow-clients--backpressure) queueing
as regular aggregated frames: a replay waits in the client's queue behind the
subscribe response and, like any normal frame, can be dropped if the backlog
overflows.

## Unsubscribe

Remove topics from subscription. Only removes specified topics; other subscriptions are preserved.

**Request:**
```json
{"command": "unsubscribe", "id": "u1", "topics": ["/topic1", "/topic2"]}
```

**Response:**
```json
{
  "status": "success",
  "id": "u1",
  "protocol_version": 1,
  "removed": ["/topic1", "/topic2"]
}
```

Topics not currently subscribed are silently ignored.

## Pause / Resume

Pause stops binary frame delivery to the client. Subscriptions and rate limits are preserved — including topics whose publisher disappears while paused: they stay subscribed and are re-acquired on a later resume once the publisher is back.
Resume restarts binary frame delivery.

**Pause Request:**
```json
{"command": "pause", "id": "p1"}
```

**Pause Response:**
```json
{"status": "ok", "id": "p1", "protocol_version": 1, "paused": true}
```

**Resume Request:**
```json
{"command": "resume", "id": "r1"}
```

**Resume Response:**
```json
{"status": "ok", "id": "r1", "protocol_version": 1, "paused": false}
```

If some subscribed topics are not currently available (publisher down) or fail to re-subscribe at resume time, the response includes an `unavailable_topics` array listing them. These subscriptions are kept and re-acquired on a later resume:
```json
{"status": "ok", "id": "r1", "protocol_version": 1, "paused": false, "unavailable_topics": ["/camera/image"]}
```

Both commands are idempotent. Smart ROS2 management: when all clients interested in a topic are paused, the ROS2 subscription is released.

## Pushed Topic Advertisement (topics_changed)

Clients can opt in to be notified when the server's (whitelist-filtered)
topic set changes, instead of polling `get_topics`.

**Subscribe Request:**
```json
{"command": "subscribe_topic_updates", "id": "tu1"}
```

**Subscribe Response:**
```json
{"status": "ok", "id": "tu1", "protocol_version": 1, "topic_updates": true}
```

The request accepts the same optional `include_schemas` boolean as
[`get_topics`](#requesting-schemas-up-front-include_schemas). When set to
`true`, this session's `topics_changed` notifications carry per-topic schemas
on their `added` entries (see below):

```json
{"command": "subscribe_topic_updates", "id": "tu1", "include_schemas": true}
```

The flag is stored per session and always taken from the latest
`subscribe_topic_updates` request, so re-subscribing without it reverts to the
name+type-only notification shape. It is independent of `topic_updates`
itself — it only changes the shape of notifications, never whether they are
sent.

**Unsubscribe Request:**
```json
{"command": "unsubscribe_topic_updates", "id": "tu2"}
```

**Unsubscribe Response:**
```json
{"status": "ok", "id": "tu2", "protocol_version": 1, "topic_updates": false}
```

Both commands are idempotent and create a session if the client does not
already have one (like `pause`/`resume`).

The server periodically polls the topic graph (see `topic_poll_interval`
below) and, for every session currently opted in, sends a **notification**
(not a response to any request — it has no `id`) whenever the topic set has
changed since the last poll:

```json
{"notification": "topics_changed",
 "added": [{"name": "/t", "type": "pkg/msg/T"}],
 "removed": ["/gone"],
 "protocol_version": 1}
```

`added` entries carry the same optional `"latched": true` badge as
[`get_topics`](#latched-transient-local-topics) entries.

For sessions that opted in with `include_schemas: true`, each `added` entry
additionally carries `encoding` + `definition` (the same fields as
[`get_topics`](#requesting-schemas-up-front-include_schemas) /
[subscribe](#subscribe)); `removed` entries are unchanged (bare names):

```json
{"notification": "topics_changed",
 "added": [{"name": "/t", "type": "pkg/msg/T",
            "encoding": "ros2msg", "definition": "message definition text"}],
 "removed": ["/gone"],
 "protocol_version": 1}
```

- `added` and `removed` may each be empty, but a notification is only sent
  when at least one of them is non-empty.
- A topic whose type changes (same name, different type) is reported as both
  removed and added.
- **Per-topic schema failure never drops a topic** (same as `get_topics`): an
  `added` entry whose schema cannot be extracted is delivered with `name` +
  `type` only, no `encoding`/`definition`. Clients must treat the schema
  fields as optional even when they opted in.
- Only whitelisted topics (see [Topic Whitelist](#topic-whitelist)) are
  considered — a non-whitelisted topic appearing or disappearing never
  triggers a notification.
- The very first poll after the server starts never sends a notification (it
  only establishes the initial snapshot); notifications begin from the
  second poll onward.
- **Clients must tolerate unknown `notification` types** appearing in future
  protocol versions and ignore ones they don't recognize.

The poll interval is configurable:
- **ROS2**: double parameter `topic_poll_interval`, default `1.0` seconds. `0` disables polling entirely.
- **FastDDS / RTI**: CLI flag `--topic-poll-interval`, default `1.0` seconds. `0` disables polling entirely.

## Heartbeat

Clients must send a heartbeat at least once per second. The default timeout is 10 seconds.

**Request:**
```json
{"command": "heartbeat", "id": "hb1"}
```

**Response:**
```json
{"status": "ok", "id": "hb1", "protocol_version": 1}
```

## Error Response

All commands may return an error:

```json
{
  "status": "error",
  "id": "req-id",
  "protocol_version": 1,
  "error_code": "ERROR_CODE",
  "message": "Human readable error message"
}
```

Error codes: `INVALID_REQUEST`, `INVALID_JSON`, `UNKNOWN_COMMAND`, `ALL_SUBSCRIPTIONS_FAILED`, `INTERNAL_ERROR`.

## Slow clients / backpressure

If a client can't keep up with the aggregated-message stream (e.g. a slow
network link or a busy renderer), it only falls behind: the server never
waits for it, so the other clients, heartbeat handling and session timeouts
are not affected, and it is not disconnected for being slow (see the reply limit below).

Each client has its own outbound queue, drained without blocking (one io
thread serves every connection):

- **Replies, latched replays and normal frames** (aggregated small topics)
  share one FIFO lane, so a reply always precedes the frames sent after it.
  Replies and latched replays are never dropped. When more than
  `client_backlog_size` normal frames, or more than 32 MiB of them, wait in
  this lane, the **oldest** are dropped. The default (1000 frames, about 20 s at 50 Hz) keeps small topics
  complete while a large frame crosses a slow link.
- **Heavy frames** ([size-class frames](#size-class-frames): a topic's large
  messages of one publish cycle) wait in a second lane, at most one per topic:
  a newer heavy frame replaces a queued one of the same topic. A client that
  keeps up receives every message. A slow client therefore
  receives the newest point cloud or image instead of a growing backlog of
  old ones.
- The sender empties the FIFO lane first, then sends the oldest heavy frame.
  A waiting heavy frame still goes out after at most `client_backlog_size`
  FIFO items, so steady small-topic traffic cannot starve it, but never
  ahead of a response or latched replay queued before it (a subscribe
  response always precedes the topic's data). A replaced heavy frame keeps its place in line.
- A client that keeps sending requests without reading the replies (more than
  64 MiB of replies and latched replays queued) is disconnected; this is the only case in which a
  slow client is dropped.

The kernel is kept from buffering a backlog of its own: every client socket
gets `TCP_NOTSENT_LOWAT` = 128 KiB (Linux, macOS), so at most that much
unsent data sits in the socket and the backlog stays in the queue above,
where stale frames can still be dropped. Data already in flight is not
limited, so fast links keep their full throughput.

A WebSocket message cannot be interrupted once started, so on a slow link a
heavy frame delays the frames behind it by its own transfer time (a 1 MB
point cloud takes about 8 s at 1 Mbit/s); small topics then arrive in a burst.
Use `heavy_frame_threshold_bytes` or a lower subscription `max_rate_hz` for
large topics when clients are on slow links.

A client's session does not time out while its data keeps reaching the
server's socket (Linux: the kernel's last-receive time): on a slow link one
frame can outlast `session_timeout`, and the client's heartbeats wait unread
behind it. A client that sends nothing (dead peer, frozen tab) times out as
usual. If a client's session does time out
server-side while its socket stays open, its queued frames are discarded (its
queued replies are kept). `pause` discards the frames already queued for the
client, so none arrives after the pause response. Requests a client sent just
before disconnecting are discarded with it.

Frames already queued (or already in the socket's send buffer) when an
`unsubscribe` is processed may still arrive **after** the unsubscribe
response — clients must tolerate binary messages for recently-unsubscribed
topics.

The FIFO lane's depth (max binary frames held per client before the oldest is
dropped; the 32 MiB byte limit is fixed) is configurable:

- **ROS2**: int parameter `client_backlog_size`, default `1000`. Must be `> 0`;
  the server refuses to start otherwise.
- **FastDDS / RTI**: CLI flag `--client-backlog-size`, default `1000`, valid
  range `1`-`1000000`.

The server's periodic statistics report the dropped normal frames and the
replaced ("shed") heavy frames.

The per-message size at or above which a message goes into its topic's heavy
frame is configurable:

- **ROS2**: int parameter `heavy_frame_threshold_bytes`, default `262144`
  (256 KiB). Must be `>= 0`; `0` disables splitting (single aggregated frame,
  legacy behavior).
- **FastDDS / RTI**: CLI flag `--heavy-frame-threshold-bytes`, default `262144`,
  valid range `0`-`1000000000`.

### Testing with a slow link

`tests/integration/slow_link.py` is a TCP relay that limits the rate toward the
client and adds latency in both directions, to reproduce a slow client on one
machine. Start it in front of the bridge and connect the client to the relay's
port (`ws://localhost:9091` here):

```bash
# about 1 Mbit/s toward the client, 80 ms round trip, bridge on port 9090
python3 tests/integration/slow_link.py --listen 9091 --target 127.0.0.1:9090 --rate-kib 128 --delay-ms 40
```

See `--help` for the options.

## TLS / wss://

The bridge can optionally serve the WebSocket endpoint over TLS (`wss://`)
using a server certificate + private key (OpenSSL). Client certificate
verification is not supported — this is server-authentication only.

TLS support is built in when the CMake option `PJ_BRIDGE_TLS` is `ON` (the
default; it needs OpenSSL). If TLS is requested from a build without it, the
server fails to start with an explicit error instead of silently falling back
to plaintext. TLS 1.0 and 1.1 are refused, and a TLS or WebSocket handshake
that takes longer than 30 s is dropped.

Configuration:

- **ROS2**: parameters `tls` (bool, default `false`), `certfile` (string,
  default `""`), `keyfile` (string, default `""`). Setting `tls: true`
  without both `certfile` and `keyfile` set is a startup error.
- **FastDDS / RTI**: CLI flags `--certfile <path>` and `--keyfile <path>`.
  Passing one without the other is a CLI11 parse error (`->needs()`); passing
  both enables TLS.

The certificate and key are loaded at startup: a missing or unreadable file,
or a key that does not match the certificate, is a startup error
(`TLS setup failed: ... key values mismatch`).

Example: generate a self-signed certificate and start the ROS2 backend with
TLS enabled:

```bash
openssl req -x509 -newkey rsa:2048 -keyout key.pem -out cert.pem -days 365 -nodes -subj "/CN=localhost"

ros2 run pj_bridge pj_bridge_ros2 --ros-args \
  -p tls:=true -p certfile:=cert.pem -p keyfile:=key.pem
```

Clients then connect via `wss://` instead of `ws://` (e.g.
`wss://127.0.0.1:9090`). With a self-signed certificate, the client must
either trust the certificate explicitly or disable peer verification (e.g.
`caFile = "NONE"` in an IXWebSocket client) — production deployments should use a
certificate signed by a trusted CA instead.

## Binary Message Format

Binary frames consist of a fixed 16-byte header followed by ZSTD-compressed payload.

### Header (16 bytes, little-endian, uncompressed)

| Offset | Size | Field | Description |
|--------|------|-------|-------------|
| 0 | 4 | magic | `0x42524A50` ("PJRB") |
| 4 | 4 | message_count | Number of messages in frame |
| 8 | 4 | uncompressed_size | Payload size before compression |
| 12 | 4 | flags | Reserved — currently always `0` (bit 0 is reserved for a future heavy-frame marker; see [Size-class frames](#size-class-frames)) |

### Payload (ZSTD-compressed)

The compressed payload contains messages in sequence:

```
For each message:
  - Topic name length  (uint16_t, little-endian)
  - Topic name         (N bytes, UTF-8)
  - Timestamp          (uint64_t, nanoseconds since epoch, little-endian)
  - Message data length (uint32_t, little-endian)
  - Message data       (N bytes, CDR-serialized from ROS2)
```

The magic bytes allow clients to validate frame integrity before decompression.

### Size-class frames

Advertised by the `size_class_frames` capability. To keep a large topic (e.g. a
`PointCloud2`) from starving small topics under slow-link backpressure, the server
does **not** weld small and large messages into one frame. Instead, messages
whose serialized size is at or above a server-configured threshold
(`heavy_frame_threshold_bytes`, default 256 KiB; `0` disables splitting) are sent
in a frame of their own topic (one per topic per publish cycle), while smaller
messages stay aggregated in a single frame. Server-side
these large frames are treated as "heavy": queued after the small-topic frames, and
replaced by a newer frame of the same topic while a slow client still waits for them
(see [Slow clients / backpressure](#slow-clients--backpressure)).

This is purely a framing change — the payload format is identical, and a publish
cycle may now emit several binary frames (at most one aggregated light frame, plus
one per topic with heavy messages — and no light frame at all when every admitted message in a
group is heavy) instead of one. Each frame is self-describing via its
`message_count`, so a client decodes them all the same way and needs no changes.

**Wire compatibility:** heavy frames are **not** marked on the wire — the `flags`
field stays `0` on every frame, because existing PlotJuggler plugins reject any
frame with `flags != 0`. Heaviness is a purely server-side scheduling property. The
`kFrameFlagHeavy` bit (0x1) is reserved for a future capability-negotiated rollout
if clients ever need to distinguish heavy frames (e.g. to surface drop indicators).
`protocol_version` is unchanged.
