# jech/dht (vendored)

- Upstream: https://github.com/jech/dht, commit `2a7fcbe65eac402c81176fc4feba671e29e6e1d6` (2026-12-09).
- Licence: MIT (`LICENCE`).
- Used by `src/network/p2p` for BitTorrent mainline DHT (BEP 5) rendezvous.

## Local change

- `send_announce_peer` sends `implied_port` (BEP 5). It is set per search from the global
  `dht_announce_implied_port` (default 1) at the moment `dht_search` starts or restarts the search. With 1,
  DHT nodes record the source port they observe. Behind a NAT, that is the mapped public port, which the
  other peer needs for hole punching. With 0, they record the given port. Eden uses this for the same-NAT
  path, which publishes the masked LAN endpoint as three announce ports.
- `dht_allow_loopback` (default 0): when set, `is_martian` accepts 127.0.0.0/8. Only the local two-process test sets it.
- Event-driven completion (`search_check`): after each get_peers or announce_peer reply, a search whose first 8
  live nodes have all replied finishes at once (pure search) or sends its announces once (announcing search).
  It then finishes when the last ack arrives. Upstream does both only from the periodic timer, 6–20 s after the
  previous step. Retransmissions are unchanged.
- `dht_search_inventory` (tracing only): a read-only copy of a search's shortlist (per node: pings, replied,
  acked, kept token length, request and reply ages) and its step age. It changes no state.
- Build-time limits (`src/network/p2p/CMakeLists.txt`): `DHT_MAX_SEARCHES=16`, `DHT_MAX_HASHES=64`,
  `DHT_MAX_PEERS=64`.
