# EDP2: decentralized two-peer rooms (wire protocol v1)

This note is the normative description of the protocol implemented in this directory. A second,
independent implementation must be able to interoperate from this note alone. The test vectors in
section 9 are checked by `src/tests/network/p2p.cpp` ("P2P interoperability vectors"). Where this
note and the code disagree, that is a bug; fix one of them and the vectors.

Words: MUST and MUST NOT are requirements for interoperability. *Informative* marks a description
of what this implementation does where another choice would still interoperate.

Notation: `||` concatenates. `u8`, `u16be`, `u32le` are unsigned integers of the stated width and
byte order. Strings are ASCII bytes without a terminator. IPv4 only.

## 1. Overview

1. One side (the **host**) creates a room and shows an 8-character code (`XXXX-XXXX`). The other
   side (the **guest**) types it.
2. Both derive the same secret from the code (Argon2id) and, from it, the DHT infohashes they meet
   on (keyed BLAKE2b).
3. Both join the BitTorrent mainline DHT (BEP 5) from **one UDP socket**. That socket is used for
   all DHT traffic, for punching, and afterwards for the game.
4. Each side classifies its own NAT from the BEP 42 `ip` field in DHT replies (section 5).
5. Each side announces on its own infohash with `implied_port=1`, so DHT nodes store the public
   mapping of that socket. It also looks up the peer's infohashes.
6. With a candidate endpoint, both sides send authenticated PROBEs (section 6) from the same socket
   until the handshake completes (simultaneous open).
7. The DHT is shut down and the socket is closed. Eden's room transport (ENet) binds the same local
   port. The host runs a two-member room with a password derived from both nonces, and the guest
   joins it (section 8).

There is no server of ours and no public listing. The exchange described here has no relay and connects two peers.

**Scope.** Rooms by code now hold up to eight members through the shared room adapter (`hub.h`), and a member can carry traffic for two others that cannot connect directly. This note does not specify that multi-member path; its statements about two peers or two members describe the two-peer exchange.

## 2. Room code

A code is eight Crockford Base32 symbols from the alphabet
`0123456789ABCDEFGHJKMNPQRSTVWXYZ` (40 bits). The grammar is implemented once, in the adapter
(`eden_room_code_canonicalize`, `eden_room_code_display`, `eden_room_code_generate`); Eden calls it
and keeps no copy.

- **Generation** (host). Five bytes from the OS CSPRNG, read as a 40-bit big-endian integer and split
  into eight 5-bit symbols, most significant first. No rejection sampling is needed.
- **Normalisation** (guest input). Case-insensitive. Remove every ASCII space (0x20) and hyphen (0x2D).
  Map `O` to `0` and `I`/`L` to `1`. Any other character outside the alphabet (including `U`, other
  punctuation, control bytes and non-ASCII spaces or dashes) makes the input invalid. The result MUST
  be exactly eight symbols. Those canonical eight ASCII bytes are the only KDF input. Example:
  `" abcd-efgh "` → `ABCDEFGH`.
- **Display.** Four symbols, a hyphen, four symbols (`ABCD-EFGH`). The copy button copies this form.

## 3. Key derivation

### 3.1 Secret

```
secret (32 bytes) = Argon2id(
    password = the 8 canonical ASCII symbols (section 2),
    salt     = "eden-p2p-room-v1"        (16 bytes),
    t (passes)       = 8,
    m (memory, KiB)  = 4096              (4 MiB; 1 KiB blocks),
    p (lanes)        = 1,
    version          = 0x13,
    tag length       = 32,
    secret key K     = empty, associated data X = empty)
```

This is RFC 9106 Argon2id. The parameters above are the production parameters and MUST be used.
The unit tests also use `m = 64, t = 1` (`TestKdfParams`). The implementation clamps m < 8 to 8 and
t = 0 to 1; production never hits either clamp.

#### 3.1.1 Why 4 MiB × 8 passes (decided 2026-12-21; earlier drafts used 32 MiB × 3)

- **Affordability.** The protocol must also run inside a Switch Skyline plugin, whose heap is small.
  4 MiB is a single allocation such a plugin can make and free before the DHT starts. Eight passes
  keep the work at one third of the old 32 MiB × 3 (32 vs 96 MiB of block passes). Expected derive
  time (inferred, not measured): ~0.05 s on a desktop core, ~0.3–0.6 s on the Switch's A57 cores.
- **What it costs an attacker (inferred from public GPU Argon2id rates, order of magnitude only).**
  A current high-end GPU manages roughly 10³–10⁴ evaluations per second at this cost. The old
  eight-digit space (10⁸ codes) therefore took about 3–30 GPU-hours; the current Base32 space
  (32⁸ ≈ 1.1×10¹² codes) is about 10⁴ times larger. The rest of this section was written for
  digits. Because the salt is fixed, that
  is a **one-time** cost: the resulting table (10⁸ × 4 ids) maps every room id back to its code for
  as long as these parameters are in use. The old 32 MiB × 3 setting raised this only about threefold.
  **No setting a Switch plugin can afford makes offline enumeration of eight digits expensive.** The
  KDF is kept only to stop casual, instant lookups; it is not the security boundary.
- **What actually limits an attacker who has the table:**
  1. **Seeing the id at all.** Room ids are visible only to DHT nodes near them or to crawlers that
     sample infohashes (BEP 51). Such crawlers exist, so assume an id can be seen within minutes.
  2. **Lifetime.** A host's code expires after 15 minutes (section 7); the guest searches for 90 s.
  3. **One verified peer.** The host completes the handshake (section 6) with exactly one peer and then
     refuses every other source, and the room admits only that peer's verified tuple (section 8). An
     attacker who knows the code can therefore only *race* the real guest for that one slot during
     the code's lifetime. That leads to a failed or wrong match, which the players see. They cannot
     join an established room or read its traffic.
  4. **Privacy.** Whoever has the code can read both sides' published public endpoints and the masked
     LAN endpoint (section 11).
- **If stronger resistance is wanted (proposal, not yet part of the protocol).** Length beats memory
  here:
  - an optional 12-digit code (10¹² codes) makes the one-time table about 10⁴ times larger
    (≈ 3×10⁴–3×10⁵ GPU-hours and ≈ 80 TB), which is impractical;
  - a coarse time epoch in the salt (for example the UTC hour, with the guest also trying the
    neighbouring hour) would turn the one-time table into a per-hour cost. That needs roughly
    synchronised clocks and costs the guest two or three derivations.
  Either is a protocol version change and waits for a decision.

### 3.2 Keyed hash

```
KH(label, data, n) = BLAKE2b(key = secret (32 bytes), digest length = n,
                             message = u8(len(label)) || label || data)
```

Here `len(label)` < 256 and 1 ≤ n ≤ 64. This is plain keyed BLAKE2b (RFC 7693, key length 32) of
the message shown.

### 3.3 Derived values

| Name | Value | Use |
|---|---|---|
| host punchable id | `KH("dht host punchable", "", 20)` | host announces here if its NAT is not symmetric |
| host symmetric id | `KH("dht host symmetric", "", 20)` | host announces here if its NAT class is EndpointDependent |
| guest punchable id | `KH("dht guest punchable", "", 20)` | same, guest |
| guest symmetric id | `KH("dht guest symmetric", "", 20)` | same, guest |
| host LAN word id *w* (w = 0,1,2) | `KH("dht host lan word", u8(w), 20)` | same-NAT path, section 4.3 |
| guest LAN word id *w* | `KH("dht guest lan word", u8(w), 20)` | same |
| host LAN masks | `KH("lan mask host", "", 6)` → mask *w* = `u16be` of bytes 2w..2w+1 | same |
| guest LAN masks | `KH("lan mask guest", "", 6)` → same split | same |
| host LAN port | `49152 + (u16be(KH("lan port host", "", 2)) mod 16384)` | preferred local port of the host; local discovery, section 4.4 |
| guest LAN port | `49152 + (u16be(KH("lan port guest", "", 2)) mod 16384)` | same, guest |
| handshake MAC | `KH("handshake mac", body, 16)` | section 6 |
| room password | `hex_lower(KH("room password", host_nonce ‖ guest_nonce, 16))` | section 8 (32 characters) |

The four main ids are "the four DHT ids". Splitting by NAT kind lets a symmetric side tell at once
that the other side is also symmetric (section 7.4).

## 4. DHT use

### 4.1 Node

- Implementation: the Rust mainline adapter (bundle 05, C ABI `eden_dht.h`) is the default on every platform.
  Each build links it as a prebuilt static library for its target (`EDEN_P2P_MAINLINE_ROOT/<rust target>/`), and
  configuring without it fails. The older jech node runs only on explicit request (`EDEN_P2P_DHT=jech`) or in a
  build configured with `EDEN_P2P_ALLOW_JECH_ONLY=ON`, whose dialog says that it lacks mainline. Asking for
  `mainline` in such a build fails with `BackendUnavailable` instead of switching. The UI logs
  `P2P: creating a room backend=<name>` (or `joining`) for each attempt.
- Standard BEP 5 mainline DHT, IPv4 only, over the one room socket bound to `0.0.0.0:<port>`.
  `<port>` is our role's LAN port (section 3.3). If that port is taken, the OS chooses one. Router
  tests fix it, and with the same-NAT path off the OS always chooses.
- Node id: 20 random bytes per session. It is not BEP 42-conformant: we don't derive it from our
  address, which we don't know when we start.
- Client version `v` = `"ED" 0x00 0x01` (informative).
- Bootstrap: resolve these names (A records only) and ping each address:
  `router.bittorrent.com:6881`, `dht.transmissionbt.com:6881`, `router.utorrent.com:6881`,
  `dht.libtorrent.org:25401`. DNS is used for nothing else. Names are resolved one per pass of the
  session loop, so DNS never holds up local discovery for long.
- No serial waits: announcing and lookups start as soon as one DHT node has answered. Local
  discovery (section 4.4) runs from the start. The session fails with "DHT unreachable" in two
  cases. Without local discovery, it fails at once if no bootstrap address could be pinged, or
  after 30 s with no answering node. With local discovery, it fails at the end of the waiting limit
  if no node ever answered.
- Implementation (informative): jech/dht with three Eden patches.
  - `implied_port` is chosen per search.
  - Loopback nodes are accepted for offline tests.
  - A search finishes, or sends its announces, as soon as its 8 closest live nodes have replied.
    Upstream waits for its 6–20 s periodic step.

  Iterative lookups keep the 14 closest nodes, with 4 queries in flight. A node is retried every
  10 s and dropped after 3 unanswered queries. An announce goes to the 8 closest nodes that
  returned a token.

### 4.2 Announce and lookup

Let `own` be our role and `peer` the other role. `kind(nat)` is symmetric only if our NAT class is
EndpointDependent. Otherwise (EndpointIndependent, Unknown or Inconsistent) it is punchable. Mixed
samples, which one odd or lying node can cause, are never a reason to refuse (section 7.4).

| What | Id | announce_peer | Cadence |
|---|---|---|---|
| Our public mapping | `own kind(nat)` id | `implied_port = 1` (the node stores the source address and port it sees) | start a get_peers+announce every 30 s |
| Our LAN words (if the same-NAT path is on and encodable) | `own LAN word id w`, w = 0..2 | `implied_port = 0`, `port = masked word w` | same, every 30 s |
| Peer lookup | `peer punchable` id and `peer symmetric` id | none (get_peers only) | restart a finished lookup every 2 s |
| Peer LAN words | `peer LAN word id w`, w = 0..2 | none | same, only if the same-NAT path is on |

- A lookup or announce for an id is not restarted while it is running: restarting a lookup resets
  it. The next one starts after the lookup has ended (search done), or after a 90 s stall.
- Our announce uses the kind of our current NAT class. Until the class settles we count as
  punchable. If the class then settles to symmetric, we announce on the symmetric id at once.
- Announcing and looking up continue while punching, because a late, better path may still arrive.

### 4.4 Local discovery (no DHT)

For two peers on one LAN. Through a shared NAT, the DHT rarely returns the other's entry, because
many nodes omit peers with the requester's IP, and the public path would need hairpinning.

- **Interface.** Take the IPv4 source address the OS routes to the internet with (section 4.3
  item 4). Use only the interface that owns this address, and only if all of these hold:
  - its address is RFC 1918 (not 100.64/10);
  - it is up and broadcast-capable;
  - it is not point-to-point and not loopback (on Windows: only Ethernet and Wi-Fi adapter types);
  - its prefix is contiguous and between /8 and /30.

  Otherwise there is no local discovery. It is also off when the same-NAT path is off.
- **Sending.** From the room socket, from the start of the session and while waiting or punching,
  send the current PROBE (section 6) every 500 ms to `directed broadcast of that interface : peer
  role's LAN port`. Never send to 255.255.255.255.
- **Receiving.** A broadcast PROBE is handled like any PROBE: its private source must be in scope
  (section 7.1). It is answered by unicast ACK and becomes a candidate. The handshake then
  completes over unicast, so one side receiving the other's broadcast is enough.
- If the peer could not bind its LAN port, our broadcast misses it. Its broadcast still reaches us,
  if we bound ours.

### 4.3 Accepting DHT values

Values are the compact 6-byte `ip(4) || port(2)` entries of get_peers replies, in network order.

1. **Reporter policy.** One report provides an unverified hint. A second independent
   reporter IP raises its scheduling priority. Neither establishes identity or permits
   hand-off. Mainline retains up to 256 in-scope values per target in insertion order.
   A new value replaces the oldest at capacity. The session's probe credits remain shared.
2. **Scope filter for public entries** (punchable and symmetric ids). Only public unicast addresses
   are accepted (section 7.1). Loopback is allowed only in offline tests.
3. **LAN words.** For each word *w*, take the port of any accepted entry on `peer LAN word id w`
   whose IP equals one of our observed public addresses. Once all three words are known:
   `words = ports XOR peer masks`; `LAN ip = (word0 << 16) | word1`; `LAN port = word2`. The result
   is used only if its address is Private (section 7.1) **and** lies on our own directly connected
   subnet: the subnet of the interface that owns our LAN address, under the same rules as local
   discovery (section 4.4), and not that subnet's network address, its broadcast address, or our own
   address. Shared public egress alone never makes us probe an internal address.
4. **Encoding our own LAN endpoint.** The LAN address is the source address the OS would use
   towards 198.51.100.1:9; this is a route lookup and sends nothing. The port is the room socket's
   local port. Each word = `(ip_hi16, ip_lo16, port)[w] XOR own mask w`. If any word is 0, DHT nodes
   would refuse port 0, so the LAN words are not published.

## 5. NAT classification (BEP 42 `ip`)

- A **sample** is a KRPC response (`y` = `r`) with a top-level key `ip` holding a 6-byte value. It
  must come from the endpoint N we sent a query to, carry the same transaction id `t`, and arrive
  within 30 s of the query. The matching query is then forgotten, so one query yields at most one
  sample. Such a sample means: node N saw us at public endpoint E, where E is `ip(4) || port(2)` in
  network order.
- Queries from other nodes, unsolicited or late responses, and `ip` values of other lengths (IPv6) do
  not count. Only the first sample per node endpoint counts, and at most 64 samples are kept. At most
  512 outstanding queries are remembered, oldest dropped first.
- Classification needs at least 3 samples. A class requires at least two thirds to agree.
  - If at least two thirds of the samples have the same E: **EndpointIndependent** (1).
  - Otherwise, if at least two thirds have the same IP: **EndpointDependent** (2), i.e. symmetric.
  - Otherwise: **Inconsistent** (3).
  - With fewer than 3 samples: **Unknown** (0), shown as "could not determine". It is never treated
    as EndpointIndependent in the UI. For announcing it counts as punchable, the optimistic choice.
- The class settles as soon as it is not Unknown, or 10 s after the first DHT node answered
  (then it stays Unknown). Nothing waits for it. Handshake messages carry Unknown until it settles
  and the settled class afterwards. A peer may therefore see Unknown in early messages, for
  example over local discovery.
- "Our observed public addresses" (section 4.3) means the IP of any sample, at any time.

The NAT class is encoded as `u8`: 0 Unknown, 1 EndpointIndependent, 2 EndpointDependent,
3 Inconsistent. Roles are encoded as `u8`: 0 host, 1 guest.

## 6. Handshake messages

All handshake datagrams start with the magic `"EDP2"` (45 44 50 32). The magic distinguishes them
from DHT traffic, which starts with `d`, on the same socket. Other datagrams are dropped.

```
header (8 bytes) = "EDP2" || u8 version(=1) || u8 type || u8 sender role || u8 sender NAT class
PROBE (40 bytes) = header(type=1) || sender nonce (16) || mac (16)
ACK   (56 bytes) = header(type=2) || sender nonce (16) || echoed nonce (16) || mac (16)
mac = KH("handshake mac", every byte before the mac, 16)
```

Each side draws a fresh 16-byte nonce from the CSPRNG per session.

**Receiving.** Drop the datagram unless all of the following hold:

- the magic matches and version = 1;
- the type is 1 (with length exactly 40) or 2 (with length exactly 56);
- the sender role is 0 or 1 and differs from ours (this also drops our own reflection);
- the MAC verifies (constant-time compare).

Then:

- **PROBE.**
  - If a peer is already verified and this nonce is not theirs, drop it.
  - In event mode an unverified guest answers an authenticated PROBE with its own PROBE
    to that source. This keeps the host punching until the guest chooses a route. A host
    still answers a PROBE with an ACK. The first valid host ACK selects the guest's route.
    The guest sends its final ACK only on that route. The host therefore verifies the
    guest on the corresponding return path, even if LAN and WAN probes cross.
  - In all other cases reply with an ACK carrying our nonce and echoing the sender nonce.
  - A PROBE never verifies the sender: anyone can replay an old PROBE.
- **ACK.**
  - If the echoed nonce ≠ our nonce, drop it (a replay from another session).
  - If a peer is already verified: drop it if the sender nonce differs. Otherwise send nothing, so
    that ACKs do not bounce forever.
  - Otherwise this is the first verification:
    1. record the sender nonce and NAT class as the peer's;
    2. mark the peer **verified**;
    3. reply once with `ACK(own nonce, echoed = sender nonce)`.
- A side is **complete** when the peer is verified and the side has sent an ACK binding the peer's
  nonce. That ACK is either the reply to the first verifying ACK, or a reply to a PROBE after
  verification.

**Event mode.** Both peers can open their NAT mappings immediately. If the host starts,
its PROBE elicits a guest PROBE. A guest PROBE elicits a host ACK, then a guest ACK on
that same route. The host's last ACK is ignored by the completed guest. After cutover
only the authenticated tuple may elicit recovery ACKs for matching PROBEs. This changes
message ordering only. A legacy guest can still select a different route in a mixed pair.

**Transcript.** The original exchange:

1. H→G PROBE(nH).
2. G→H ACK(nG, nH). H is verified and complete.
3. H→G ACK(nH, nG). G is verified and complete.
4. G→H ACK(nG, nH). This is G's single reply to its first verifying ACK, and it is byte-identical
   to message 2. H ignores it.

Both directions may start at once, and probes cross. Any datagram may be lost: PROBEs repeat every
100 ms until complete, and a side that lost the ACK it needed keeps probing until it gets one.

## 7. Punching

### 7.1 Address scope

| Scope | Ranges | Used for |
|---|---|---|
| Loopback | 127/8 | offline tests only |
| Private | 10/8, 172.16/12, 192.168/16, 100.64/10 | same-NAT path only (LAN words) |
| Special | 0/8, 169.254/16, 192.0.0/24, 192.0.2/24, 198.18/15, 198.51.100/24, 203.0.113/24, 224/4, 240/4 | never sent to |
| Public unicast | everything else | DHT entries |

A probe is sent only to an in-scope candidate. A datagram from an out-of-scope source is neither
answered nor adopted.

### 7.2 Candidates and timers

- V2 keeps at most 64 pending hints and 8 active hints. On overload an unprobed
  eviction can be offered again. Up to three corroborated hints may precede a
  waiting single report. First sends have eight credits and refill two per second.
  Retries have sixteen credits and refill one per second. A hint may retry at
  one and three seconds and expires five seconds after its first send.
- An expired hint re-arms only when the running lookup reports the same value
  again (at most one re-report per value per second reaches the puncher). The
  re-armed hint gets one more five-second life; its opening probe is paid from
  the retry credits, after due retries and only into a free active slot, so it
  never delays or preempts a fresh hint's first send. A repeat of the value
  without a new report stays retired.
- A MAC-valid PROBE can earn one ten-second probing window per source and nonce.
  Up to four sources receive probes every 100 ms. At 256 remembered pairs new
  PROBEs still receive budgeted replies without granting fresh priority. An ACK
  echoing our current nonce is required for hand-off.
- During punching the rolling one-second reply ceilings are 10 per endpoint and
  40 in total. One slot under each ceiling is reserved for the completing ACK.
  Discovery continues until authentication, cancellation, transport failure or
  the absolute room deadline (section 7.3). Hints never reset that deadline.
- On completion, record the peer endpoint (the source of the completing datagram), send the final
  ACK, and hand off at once (**event hand-off**, the default). The state is Connected.
  The room socket then carries a bounded responder that answers only a MAC-valid PROBE from the
  verified peer tuple carrying the verified peer nonce, with the precomputed ACK. It allows at
  most 20 replies and lives at most 10 s, it is retired when the second member is admitted, and
  its secret is wiped on expiry. A peer whose final ACK was lost therefore still completes through
  its next PROBE.
- Recovery switch `EDEN_P2P_HANDOFF=linger` (the earlier default behaviour): **linger** instead. Keep
  answering PROBEs, so the peer can complete too, even if our ACKs are being lost. The linger ends
  300 ms (formerly 1 s) after the later of completion and the last authentic datagram from the
  peer (a complete peer stops probing), and never more than 5 s after completion. Then the state is
  Connected.
- Known limits of the event default:
  - Crossed LAN/public routes (section 6, event mode) are covered only by the compiled
    two-event-peer regression test, not by a live run. All live runs so far had the LAN path off.
  - A mixed pair, one legacy (linger) peer and one event peer, has not been run live. A legacy
    guest can still select a different route from the one the host completed on.

### 7.3 Waiting limits

- The host waits up to 15 min for the handshake ("code expired").
- The guest waits up to 90 s ("no room with this code").

### 7.4 Both symmetric

V2 records symmetric reports as telemetry and continues to try eligible paths.
An unverified symmetric entry cannot end discovery early.

## 8. Hand-off to the room transport

- After Connected, the DHT is shut down and the socket is closed. The NAT mapping stays open for a
  while (the UDP mapping timeout of the NATs involved, typically ≥ 30 s), so the next step must
  follow at once.
- **Who hosts.** The host (code creator) hosts. Eden: `Room::Create` on the same local port, at most
  2 members, password = room password (section 3.3); then a local join. The room admits only two
  transport sources, and checks this before the password: the verified peer endpoint (exact address
  and port), and the host's own loopback member. The guest joins
  `peer endpoint` with ENet bound to the same local port (`client_port`) and the same password.
- The room password is a 32-character lowercase hex string. Both sides derive it identically from
  `host_nonce ‖ guest_nonce`, whatever their own role.
- Game traffic after this point is ordinary Eden room protocol (ENet). It is not part of EDP2.
  An SSC peer would have to speak that protocol, or replace this step with its own transport while
  keeping sections 2–7.

## 9. Test vectors

Code `12345678`; host nonce `000102…0f`; guest nonce `101112…1f`. The host's NAT class is 1 and
the guest's is 2. The exchange is the four-message transcript of section 6. The values were
computed independently (Python BLAKE2b plus an RFC 9106 Argon2id checked against the RFC's own
vector), and the unit test checks this code against them.

**Production KDF (m = 4096, t = 8, p = 1)**

```
secret          809acb70ae266ebc5a0c19489065ab6504d317af3234726db47bf6d4de0685f3
host punchable  e3d523cf5b6916333fe8b1a66551bc36d402beb7
host symmetric  f1ef426f6d19cc5ab5cc289659409be604624ad3
guest punchable 86700286c0e67fab00b1a12c5b8500ae0b5778b7
guest symmetric 2cb7b73a96214fc29ab92c8189e56acfb4bcda21
host LAN ids    569ae13084fe20c115af7e244ee371968192eaa9
                0faabee4266302b27a97b076051ed4543e3bd157
                b8a319a89cc2ab3fce5cbc8733ae19929813adec
guest LAN ids   620eb80c0c2d80befacdb60de321dab7101bbba4
                410119a85e2f5c267bf41cdbe1577dbe2548c747
                e944157046a212f68b4f1261ac7e7a73ed357437
host masks      3038 c0e8 d73a
guest masks     cd35 56ba 79e5
LAN ports       host 59876, guest 52005
host PROBE      4544503201010001000102030405060708090a0b0c0d0e0fb95b746ddbcfc9ba08d113316c0d8306
guest ACK       4544503201020102101112131415161718191a1b1c1d1e1f000102030405060708090a0b0c0d0e0f
                988afcf015926d5ad25ac5939abc1bd3
host ACK        4544503201020001000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f
                604630bd9a64d781dcc603580d7bc9af
room password   8107df533627470c678900d1b29662a3
host LAN 192.168.1.23:50000 -> announce ports f090 c1ff 146a
```

**Test KDF (m = 64, t = 1, p = 1)**

```
secret          fd294285bf9bf201a31749bebe7d8b5fcaedb2c5ec75db68f199bcb191ad19f6
LAN ports       host 55008, guest 58275
host PROBE      4544503201010001000102030405060708090a0b0c0d0e0f4011c92201263ba47c0d5cd6d23e8463
room password   d0f1bb87764f570dc3a5c2eb58677314
```

The full test-KDF set is in the unit test.

## 10. Resource limits and environment

The protocol needs:

- one UDP socket;
- a monotonic millisecond clock;
- a CSPRNG (code, nonces, DHT node id, DHT tokens);
- DNS A lookups of the four bootstrap names.

It needs no threads: everything is driven from one poll loop (wait ≤ 100 ms for a datagram, then
run timers).

Peak memory of the core (informative, this implementation):

| Part | Bound |
|---|---|
| Argon2id work area | 4 MiB, freed before the DHT starts. This is the peak. |
| DHT routing table | ≤ 160 buckets × 8 nodes × ~200 B ≈ 250 KiB worst case; typically < 30 KiB |
| DHT searches | ≤ 16 slots (9 used) × ~3.3 KiB ≈ 53 KiB |
| Others' announces stored by us | ≤ 64 hashes × 64 peers × 32 B ≈ 128 KiB (build caps; upstream defaults are far larger) |
| Received values per searched id | ≤ 256 values × ≤ 8 reporters; ≤ 9 ids |
| NAT samples | ≤ 64 |
| Candidates / early datagrams | ≤ 8 / ≤ 32 × ≤ 4 KiB |
| Receive buffer | 4 KiB |

After key derivation, the core stays well under 1 MiB.

Depends on the desktop and Android environment (not part of the protocol):

- `Session` runs the poll loop on one worker thread, so the UI stays responsive. A Switch plugin can
  call the same loop from its own task.
- Each bootstrap name is resolved on a detached helper thread, and the loop waits at most 3 s for it,
  because `getaddrinfo` cannot be cancelled. This keeps a cancel prompt. A Switch port can use its
  resolver's own timeout instead.
- The LAN address comes from a UDP `connect()` plus `getsockname()` route lookup.
- Local discovery reads the interface list (`getifaddrs`; `GetAdaptersAddresses` on Windows) and
  needs `SO_BROADCAST` on the room socket. A Switch port must find its own interface, netmask and
  broadcast permission.
- Tests only: the environment switches `EDEN_P2P_LOCAL_PORT` (fixed port) and `EDEN_P2P_NO_LAN=1`
  (same-NAT path off). `EDEN_P2P_DHT_DEBUG` prints a DHT trace that contains addresses, but only in developer builds
  compiled with `EDEN_P2P_DHT_TRACE`. Shipped builds have no trace.
- The hand-off in section 8 uses Eden's room server classes in-process.

## 11. Privacy

Creating or joining a room publishes the device's public IP address and port, and the masked LAN
address, to DHT nodes. Anyone who knows or enumerates the code can read them. Logs and test evidence
of this implementation contain no addresses, ports or codes.
