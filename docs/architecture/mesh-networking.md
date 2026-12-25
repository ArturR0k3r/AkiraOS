---
title: AkiraMesh — Layered Architecture & Packet Routing
---

# AkiraMesh

Custom mesh network stack. Multi-hop, works over LoRa/sub-GHz/BLE radios.
Code: `src/connectivity/mesh/`. Public API: `include/connectivity/akira_mesh.h`.

## Layers

Each layer only talks to the one below it.

```mermaid
graph TB
    classDef caller fill:#95a5a6,stroke:#fff,color:#fff
    classDef layer fill:#4A90E2,stroke:#fff,color:#fff
    classDef phy fill:#50C878,stroke:#fff,color:#fff
    classDef helper fill:#f39c12,stroke:#fff,color:#fff

    CALLER["caller (shell, app, OTA)"]:::caller

    subgraph STACK[" "]
        direction LR
        TRANSPORT["Transport — mesh_transport.c<br/>reliable (ACK+retry) + unreliable send, encryption"]:::layer
        ROUTER["Network — mesh_router.c<br/>pluggable routing interface (start/resolve/queue_pending/tick)"]:::layer
        MAC["MAC — mesh_mac.c<br/>priority TX queue + CSMA/CA, only file allowed to touch the radio"]:::layer
        TRANSPORT --> ROUTER --> MAC
    end

    PHY["PHY — radio_interface.h<br/>the actual chip (LR2021, CC1121, BLE)"]:::phy
    WAVES["radio waves"]:::caller

    CRYPTO["mesh_crypto.c / mesh_session.c<br/>encrypt/decrypt, ECDH key setup"]:::helper
    AODV["mesh_aodv.c<br/>current router impl, registers into mesh_router.c"]:::helper
    MANAGER["mesh_manager.c<br/>wiring: starts each layer, routes RX frames, shared retry timer"]:::helper
    APP["mesh_app_dist.c<br/>splits a WASM app into chunks, one more caller into Transport"]:::helper

    CALLER --> TRANSPORT
    MAC --> PHY --> WAVES
    TRANSPORT -.encrypt/decrypt.-> CRYPTO
    AODV -.mesh_router_register.-> ROUTER
    AODV -.RREQ/RREP/RERR/beacon, mesh_mac_send.-> MAC
    MANAGER -.wiring + RX routing.-> STACK
    APP -.mesh_transport_send_reliable.-> TRANSPORT
```

Send path: `CALLER → TRANSPORT → ROUTER → MAC → PHY → WAVES`.
`mesh_crypto.c`/`mesh_session.c`, `mesh_aodv.c`, `mesh_manager.c`, and
`mesh_app_dist.c` aren't layers — they're helpers the layers above call
directly (or, for AODV, register into), not links in the send path itself.
Transport calls Crypto directly; Router just dispatches to whichever
implementation is registered (`mesh_aodv.c` today; a second protocol like
BATMAN could register the same way) and has no routing logic of its own;
`mesh_manager.c` starts each layer and routes RX frames back up;
`mesh_app_dist.c` is a second caller straight into Transport
(`mesh_transport_send_reliable`) used only for WASM app-chunk transfer —
`akira_mesh_send`/`_unreliable` (shell/app/OTA) call Transport directly and
never go through it. `mesh_aodv.c` also talks to MAC directly for its own
control frames.

## Sending a Packet

1. You call `akira_mesh_send(dest, data, len)`.
2. Transport asks Network: "do I have a path to `dest`?"
   - **Yes (warm)** → encrypt, hand to MAC, done.
   - **No (cold)** → Network broadcasts a "who has this ID?" request
     (RREQ) and Transport holds the message.
3. Every node that hears the RREQ remembers "packets for the sender go back
   this way," then re-broadcasts it one hop further (unless it's the
   target).
4. The target replies (RREP), tracing the same path back. Every node
   along the way now also knows "packets for the target go this way."
5. When the reply reaches the original sender, the held message gets
   encrypted and sent immediately — no need to call `akira_mesh_send`
   again.
6. MAC puts the frame on the radio. Every neighbor hears it; only the one
   with a matching route re-sends it further. This repeats hop by hop
   until it reaches the target.

A route is forgotten after `CONFIG_AKIRA_MESH_ROUTE_LIFETIME_S` unused. A
broken link mid-route triggers a local retry (find a new path from where it
broke) before giving up.

## Encryption (E2EE)

- Every 1-to-1 message is encrypted, no exceptions. Broadcasts are not
  (no single recipient to encrypt to).
- Keys are set up for free during route discovery: the RREQ carries the
  sender's public key, the RREP carries the target's — both sides run ECDH
  and get the same shared key without a separate handshake.
- Each message: fresh random nonce, AES-256-CTR encryption, HMAC-SHA256 tag.
  Receiver checks the tag before trusting anything; bad tag = silently
  dropped.
- A session key lasts `CONFIG_AKIRA_MESH_SESSION_LIFETIME_S` idle, refreshed
  automatically while a transfer is active so it never expires mid-transfer.

## MAC / Channel Access (`mesh_mac.c`)

Sole owner of the radio's send/recv calls. Everything above enqueues a
frame instead of touching the radio directly.

```mermaid
graph LR
    classDef lane fill:#4A90E2,stroke:#fff,color:#fff
    classDef thread fill:#f39c12,stroke:#fff,color:#fff
    classDef radio fill:#50C878,stroke:#fff,color:#fff

    CRIT["critical<br/>BEACON/RREQ/RREP/RERR"]:::lane
    HIGH["high<br/>ACK"]:::lane
    MED["medium<br/>STATUS_QUERY/RESP"]:::lane
    LOW["low<br/>DATA/APP_CHUNK/STREAM_DATA"]:::lane
    TX["TX thread<br/>polls lanes top-down"]:::thread
    CCA{"channel clear?<br/>(CCA)"}
    RADIO["radio-&gt;ops-&gt;send()"]:::radio

    CRIT --> TX
    HIGH --> TX
    MED --> TX
    LOW --> TX
    TX --> CCA
    CCA -- clear --> RADIO
    CCA -- "busy: requeue own lane\n+ random backoff" --> TX
```

- **4 priority lanes**, one `K_MSGQ` each — a frame is routed to a lane by
  its `msg_type` (`mesh_mac_send()` for direct sends,
  `mesh_mac_prio_for_msg_type()` for relayed/retransmitted frames).
- **Strict priority**: the TX thread checks critical first, then high,
  medium, low — every iteration. A lower lane starves only under sustained
  higher-lane traffic.
- **CCA is a single non-blocking RSSI check**, not a blocking wait: busy →
  the frame goes back to the tail of its own lane with a random backoff
  timestamp, and the thread immediately re-polls from the top. This is why
  a critical frame arriving mid-backoff doesn't wait behind a low-lane
  frame's CCA retry. Capped at `CONFIG_AKIRA_MESH_CCA_MAX_RETRIES` — after
  that it sends regardless, since CCA reduces collisions but the ACK/retry
  layer above is the actual reliability backstop. Only meaningful on radios
  advertising `RADIO_CAP_CCA` (CC1121/LR2021); skipped for BLE.

### TDMA (`macs/mac_tdma.c`)

The other MAC, chosen at mesh init; CSMA (`macs/mac_csma.c`) stays the default. Build it with
`CONFIG_AKIRA_MESH_MAC_TDMA=y`. All nodes of a network run the same MAC. The radio must report
RX time (LR2021 only so far).

A cycle is `slot_count` slots of `slot_ms` plus one contention slot, by default 8 x 300 ms
(2.7 s, at most 8 nodes within two hops). One node is the **host** and defines the cycle. The
others take time from its beacons, relayed hop by hop, and pick a slot free within two hops.
A node sends only in its slot, several frames if they fit; beacons also use the contention
slot.

```c
cfg.mac  = AKIRA_MESH_MAC_TDMA;
cfg.tdma = (akira_mesh_tdma_config_t){
    .role       = AKIRA_MESH_TDMA_HOST,          /* or _NODE */
    .slot_count = AKIRA_MESH_TDMA_DEFAULT_SLOT_COUNT,  /* host only */
    .slot_ms    = AKIRA_MESH_TDMA_DEFAULT_SLOT_MS,     /* host only */
    .slot       = AKIRA_MESH_TDMA_SLOT_AUTO,     /* or a fixed index */
};
```

- Shell: `mesh init 01 lora gw tdma-host`, `mesh init 02 lora tdma`; `mesh info` shows sync,
  level, slot and slot conflicts.
- WASM: `mesh_set_tdma(role, slot_count, slot_ms, slot)` before `mesh_init()`, capability
  `mesh.config`.
- Until a node hears a host and has a slot it transmits nothing and `send` returns `-ENOTCONN`. It goes
  quiet again after `CONFIG_AKIRA_MESH_TDMA_STALE_CYCLES` (12) cycles without the host.
- Latency is about `hops x cycle`; the ACK timeout is twice that.

**Limits**

- Beacons are not authenticated: anyone in range can disturb time and slots.
- **Duty cycle:** nothing enforces it. A busy node transmits for a large part of its slot every
  cycle, which can exceed the 868 MHz sub-band limit; check the limit before field use.
- Tested on two boards only. Relaying over three or more hops and slot reuse are untested.

## Packet Format

Every frame has the same 21-byte header, then a type-specific body:

| Field | Meaning |
|---|---|
| `msg_type` | what kind of frame (data, route request, ack, ...) |
| `ttl` | hop budget, drops to 0 = frame dies |
| `src_id` / `dest_id` | original sender / final destination — **never change**, even across hops |
| `seq_num` | sender's counter, used to detect duplicates |

Note: `src_id`/`dest_id` are who started/wants the message, not who just
sent you the radio packet. Route-finding frames (RREQ/RREP) separately track
"immediate previous hop" for that.

## Reliability

- **Normal send** (`akira_mesh_send`): waits for an ACK, retries a few
  times, then gives up. Queues and triggers route discovery on a cold
  route.
- **Unreliable send** (`akira_mesh_send_unreliable`): fire-and-forget, no
  ACK, no retry. Needs an already-known route and session key — fails fast
  (`-EHOSTUNREACH` / `-ENOTCONN`) instead of queuing on a cold route. Still
  E2E encrypted like normal send.
- **Stream mode** (`akira_mesh_send_stream`): for bigger payloads. Sends a
  batch of frames, checks once which ones landed, resends only the gaps.
  Needs an already-known route (send a normal message first).
- **App distribution**: same idea as stream mode, one chunk per ACK,
  resumable if interrupted.

## File Map

| File | Job |
|---|---|
| `mesh_manager.c` | wiring, public API, RX routing |
| `mesh_mac.c` | radio access, priority TX queue |
| `macs/mac_csma.c` / `macs/mac_tdma.c` | when to transmit (CCA and backoff, or time slots) |
| `macs/tdma_sched.c` | TDMA slot arithmetic, host-testable |
| `mesh_aodv.c` | route finding (AODV) |
| `mesh_router.c` | pluggable router registry (register/get_active) |
| `mesh_transport.c` | reliable + unreliable send, encryption, stream mode |
| `mesh_app_dist.c` | WASM app transfer |
| `mesh_crypto.c` / `mesh_session.c` | encryption primitives, key storage |
| `mesh_routing.c` | shared tables (routes, pending sends, dedup) |
