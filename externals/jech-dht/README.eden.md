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
