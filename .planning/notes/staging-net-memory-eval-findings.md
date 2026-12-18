# GeniusSDK Staging Fleet — Memory Eval Findings
Date: 2026-12-17 · WSL2 (32 GB, 32 cores) · local build `222506cf6` · 5 nodes net 333

> **Provenance:** eval executed 2026-12-17 on the operator's WSL2 box against
> the pulled staging-net fleet (`~/staging/node1..5`, net 333, genesis
> `QmPZyns…`). Raw evidence artifacts referenced below stay on that box under
> `~/staging/` (`node5-probe-evidence.log`, `node5-payout-failure-evidence.log`,
> `memprof-node5.{dump,maps}`, `memprof.cpp` + `run-with-memprof.sh`, mem-eval
> CSVs, watchdog log) — the narrative and all conclusions are self-contained
> here. Follow-ups tracked for the team: settled-tombstone on terminal
> ProcessingDone, give-up-after-N, delta broadcasts, bounded
> `m_pending_messages`, `is_processor` emission in `_sgns_trust_payload`.
> The change-gate referenced below landed as SuperGenius commit
> `perf(crdt): gate head broadcasts on set change`.

## Original questions (answered)

1. **Do we need the server's keychain?** NO. `node.key` is sufficient:
   `GeniusAccount::GenerateGeniusAddress` derives the SGNS account deterministically
   from the key (sign ElGamal pubkey → sha256 → seed) and re-saves it into LOCAL
   secure storage at boot. `secure_storage_id` is only a record of the derived B₁
   address (already in `sgns_config.json:authorized_full_node`). Verified live:
   all 5 nodes booted keyed, READY, `head=QmPZynsQE2hhJvQdYuC66bMzEdknpYaPTE2vtwFg3xarrf`
   matches `deploy/staging-net/staging-net.json:genesis_cid`.
2. **Linux requirement discovered:** a Secret Service is mandatory (libsecret).
   WSL had gnome-keyring installed but NOT running. Fix: repo's CI-proven
   `deploy/sgns-node-wrap.sh` under `dbus-run-session` (empty-password login keyring).
3. **node.key files were mode 644 → service rejects (exact-0600 policy). Fixed.**

## Memory findings (the OOM reproduced locally)

- Boot baseline: **1.4–1.7 GB RSS/node**, ~40 MB shared binary text, file-backed only ~40 MB.
- Uncapped growth: **+150–500 MB/min** → within 20 min: node1 5.2 GB, node3 4.6 GB,
  node5 4.3 GB, node4 2.3 GB. On the 16 GB server (5 × ~3.2 GB) this is the OOM.
- **WITH the arena cap, growth CONTINUES (slower)**: after ~1.5 h node1 hit 6.3 GB,
  node3 5.8 GB, node2 4.1 GB (node4 flat 1.4 GB) → TWO stacked causes; the second
  is a genuine live-heap leak (attribution below).
- Composition (node1 @ 5.2 GB): **`[heap]` 4679 MB + 409 MB per-thread arenas**.
- **Mitigation A (applied): `MALLOC_ARENA_MAX=4`** (drop-in
  `~/.config/systemd/user/sgns-staging-node@.service.d/arena.conf`) — kills the
  arena amplification (node2 flat ~2.0 GB vs controls 4-5 GB+ over 8 min).
  Applies identically to the GitHub release binary (same glibc).
- **Mitigation B (applied): userspace watchdog** `~/staging/mem-watchdog.sh`
  (4000 MB threshold, restarts ONE node/cycle; WSL user session has NO cgroup
  delegation so MemoryMax is unavailable). Log: ~/staging/watchdog.log.

## HEAP LEAK ATTRIBUTION (LD_PRELOAD profiler: ~/staging/memprof.cpp)

Node5 live heap 1.05 GB / 465K allocs (~50 min uptime; dump+maps saved as
~/staging/memprof-node5.{dump,maps}; addr2line fails on this build's DWARF —
symbolize with gdb `info symbol <ra-base>`):

| live | cnt | call site | verdict |
|------|-----|-----------|---------|
| 461 MB | 3,702 | `std::vector<uint8_t>::operator=` | pending-queue payload copies |
| 315 MB | 5,052 | `libp2p::gossip::fromString()` | gossip core message cache |
| 118 MB | 540 | `GossipPubSub::flushPendingMessages()` | in-flight batch vector |
| 40 MB | 10,542 | `rocksdb::Snappy_Uncompress` | normal block reads (not a leak) |
| 11 MB | 233K | `Multihash` ctors (pairs) | balanced churn (not a leak) |
| 6 MB | 4 | `YamuxedConnection::doWrite` | per-peer write queues |

~90% of live heap = **gossip pubsub pipeline**. Producer:
`SuperGenius/src/crdt/globaldb/pubsub_broadcaster_ext.cpp:442` — every CRDT delta
broadcasts via `PublishBuffered`.

### Retention flaws (code pointers)
1. `thirdparty/ipfs-pubsub/src/ipfs_pubsub/gossip_pubsub.cpp:1195-1206` —
   `PublishBuffered` captures `topic` AND `message` **by value into the strand
   lambda, then copies again** into `m_pending_messages` (double retention).
2. `gossip_pubsub.hpp:383` — `m_pending_messages` is **UNBOUNDED**: no max
   count/bytes, no drop-oldest policy; when gossip's strand saturates it grows
   without limit.
3. libp2p gossip core (thirdparty/libp2p) retains messages in its cache +
   per-peer Yamux write queues (`fromString`: 5K live objects) — review
   mcache window / seen-history sizing.
4. Growth scales with connectivity: node1 (bootstrap hub) worst at 6.3 GB;
   node4 (least connected) flat — consistent with pubsub fan-out retention.

### THE CONTINUOUS WRITER (gdb backtrace proof, 2026-12-17 19:15)

Breaking on `CrdtDatastore::AddDAGNode` (self-created writes only) caught the
writer on the FIRST hit, on an idle 2-node mesh (DB grew 11MB/90s with zero
user activity):

```
ProcessingServiceImpl::SendChannelListRequest timer
 -> ProcessingServiceImpl::HandleRequestTimeout()
 -> SubTaskEnqueuerImpl::EnqueueSubTasks()
 -> TaskQueueImpl::GrabTask()
 -> TaskQueueImpl::MoveExpiredTaskLock() -> LockTask()
 -> GlobalDB::Put() -> CrdtDatastore::PutKey -> Publish -> AddDAGNode
```

**Full causal chain of the OOM:**
1. The pulled CRDT data carries a SHARED, stale processing task queue.
2. Every node's ProcessingService timer locks/expires tasks in the
   CRDT-backed queue - continuous novel writes (~30/s/node), no config switch
   exists (GENIUS_PROCESS is unit-file convention, read by NO code).
3. Each write -> new head -> UpdateCRDTHeads -> pendingBroadcastTopics_ ->
   INSTANT RebroadcastHeads of the FULL head set per topic (not a delta).
4. Peers receive -> their ProcessingService reacts to the same queue -> writes
   -> broadcasts: cross-node positive feedback, quadratic in mesh size
   (5-node storm ~2GB/min/node; 2-node mesh ~7MB DB growth/min).
5. Payloads = full head set + full address list, growing over time (125KB avg
   morning -> 637KB avg evening dump); retained in the UNBOUNDED
   m_pending_messages, gossip core cache, Yamux write queues -> multi-GB heaps.
6. glibc arenas (8 x cores x 64MB) amplify retention on top (capped via
   MALLOC_ARENA_MAX=4).

The change-gate (added to CrdtDatastore::Broadcast, rebuilt via make -j8 +
make install) is correct but only removes the UNCHANGED-set heartbeats; it
cannot gate these writes because the head set genuinely changes every time.

### Fix directions for the team (updated, ranked)
1. **ProcessingService idle churn** - `GrabTask`/`MoveExpiredTaskLock` writes
   continuously on a queue with no real jobs: no-write-on-no-change, and/or a
   consumer so the stale queue drains once and stops.
2. **Broadcast DELTAS, not full sets** - heads diff vs last-announced set so
   message size stays bounded by actual novelty.
3. **Bound `m_pending_messages`** (bytes/count, drop-oldest) + move-capture.
4. jemalloc/tcmalloc via CommonTargets.cmake masks arenas only.

## SERVER RESULTS AFTER is_processor=false (operator report, 2026-12-17 ~20:00)

Operator flipped ONLY `is_processor: false` on the server (no arena cap, no
rebuild). Results:
- CRDT sync from a thirdparty node: ~1000x faster (validates the diagnosis:
  the pubsub channel was starved by the duplicate full-set storm).
- Memory still grows to ~20% (3 nodes) / ~10% (2 nodes) of 16GB (~3.2/1.6GB)
  — bounded-ish plateau, no longer a runaway to OOM.

### Why residual growth is expected (the server has 1 of 3 mitigations)

| Mitigation | Local fleet | Server | Effect if missing |
|---|---|---|---|
| is_processor=false | YES | YES | carousel (the big one) — fixed |
| MALLOC_ARENA_MAX=4 | YES | **NO** | glibc retains 8 x cores x 64MB arenas per process; residual churn (heartbeats, traffic, DB reads) blooms instead of releasing |
| change-gate (rebuild) | YES (uncommitted diff) | **NO** (release binary) | every node still broadcasts its FULL head set every 60s heartbeat; server DAG history is larger than local → bigger payloads → more churn on every peer |

The 3-vs-2 node asymmetry tracks per-node traffic (hub/more-connected nodes
churn more → arenas retain more). Also verify the server config key is spelled
exactly `is_processor` (the sync speedup proves it took effect, so likely fine).

### Server remediation for the residual (in order)

1. Arena cap (config-only, immediate — the multiplier). NOTE: only the unit
   template /etc/systemd/system/sgns-staging-node@.service exists on the
   server; the .d drop-in directory does NOT exist until these commands
   create it (that is the point — never edit the .service template itself):
   sudo mkdir -p /etc/systemd/system/sgns-staging-node@.service.d
   printf '[Service]\nEnvironment=MALLOC_ARENA_MAX=4\n' | sudo tee /etc/systemd/system/sgns-staging-node@.service.d/arena.conf
   sudo systemctl daemon-reload && sudo systemctl restart sgns-staging-node@{1..5}
   Verify: `systemctl cat sgns-staging-node@1.service` shows the drop-in
   appended; ground truth is the running process env:
   `tr '\0' '\n' < /proc/<node-pid>/environ | grep MALLOC`
   (Adjust unit name if the server runs a different unit shape; the drop-in
   works on any systemd unit that ExecStarts the node.)
   Expected: 10-20% -> low single digits per node, bounded.
2. change-gate rebuild (removes the 60s heartbeat churn entirely): pick up the
   uncommitted SuperGenius/src/crdt diff from this eval (or wait for the team's
   product fixes: settled-tombstones + delta broadcasts).
3. Product fixes for full closure: settled-tombstone on terminal
   ProcessingDone, give-up-after-N, delta broadcasts, bounded
   m_pending_messages (all documented above).

## WHY THE PAYOUT FAILS (probe 2, evidence: ~/staging/node5-payout-failure-evidence.log)

With TransactionManager=debug on the probe node, the exact decline chain:

```
Fetching escrow from processing DB at 0xf5bf300e...   (escrow fetch SUCCEEDS)
Transaction enqueuing -> state CREATED
BuildUTXOWitness: Missing input UTXO for transaction 990159... and key 351d2355...:0
SendTransactionItem: Missing required UTXO witness for tx=990159... type=transfer
Pre-broadcast validation failed ... Rolling back, staying READY
-> state 5 (FAILED)  -> "Escrow payout ... ended in state 5"
```

**Root reason: the escrow outputs are already SPENT.** These zombie tasks were
processed AND paid on the server long ago (that's why their results are cached
in the CRDT — CHECK_IS_PROCESSED 1 of 1). A spent output no longer exists in
the UTXO set, so every re-payment attempt fails pre-broadcast validation
("Missing input UTXO"). The queue entries survived in the pulled task-queue
state with NO settled-tombstone, so GrabTask re-offers them forever.

Observed: THREE zombies (b07b117b, d5ad1ec9, fc3faf3c) cycling round-robin
every ~4-5s on one processor node; x5 nodes = the server's 24/7 write storm.

**Product fix (precise):** when ProcessingDone reaches a terminal state —
CONFIRMED payout OR a permanent decline (missing/spent escrow UTXO) — write a
settled-tombstone that removes the task from the shared queue; plus
give-up-after-N-failures so one unpayable task can't cycle a fleet. Combined
with is_processor gating (already applied) and the earlier recommendations
(delta broadcasts, bounded pending queue), this closes the whole cascade.

## Q1 RESOLVED — the probe: tasks DO get processed; the ESCROW PAYOUT fails

node5 probe (is_processor=true + 6 processing loggers=debug, evidence saved:
`~/staging/node5-probe-evidence.log`) caught a full cycle at 19:37:

```
QUEUE_REQUEST_TIMEOUT -> Grabbed task b07b117b-... (LockTask CRDT write)
 -> Processing node CREATED -> CHECK_IS_PROCESSED: 1 of 1
 -> SUBTASK_QUEUE_PROCESSING_COMPLETED
 -> ProcessingDone: SUCCESS PROCESSING TASK  (instant: results already in CRDT)
 -> Creating the payout transaction
 -> [error] Escrow payout transaction 058d22fe... ended in state 5
 -> (3s later) QUEUE_REQUEST_TIMEOUT -> grabbed the NEXT stale task d5ad1ec9...
```

`state 5` = `TransactionStatus::FAILED` (TransactionManager.hpp:147:
CREATED/SENDING/CONFIRMED/VERIFYING/UNCONFIRMED/FAILED/INVALID). The queue is
full of ZOMBIE tasks — already processed historically (results cached in the
shared CRDT), but their escrow can no longer be paid (stale/spent escrow from
the server's history). The settlement leg always fails, so the task never
reaches its terminal paid state, never leaves the pool, and every processor
node re-runs grab->process->payout-fail on all of them forever (~3-5s cadence;
locks expire via MoveExpiredTaskLock and the zombies re-offer).

So "grab one and do it" is literally what happens — the swarm is not failed
grabs but UNSettlABLE tasks cycling: each pass = lock write + payout attempt
+ broadcast amplification.

## Q2 RESOLVED — GeniusSDK .planning rationale (and the documented pitfall)

- `GeniusSDK/.planning/REQUIREMENTS.md:4` (Core Value): "node runtime config
  (DHT, ports, full-node, **processor**) move out of the C API entirely" —
  processor-ness became a deliberate config-file concern.
- `research/FEATURES.md D2`: default config shape is `node_type: Light,
  is_processor: true` — rationale: the SDK's expected embedder (a game doing
  AI processing) IS a processor; default-true is intentional for the SDK
  use-case.
- `research/PITFALLS.md:13`: **explicitly warned** — "If these files don't
  exist, the engine uses hardcoded defaults (Light node, is_processor=true)
  ... will silently get different behavior." The exact trap that caught the
  staging fleet was documented in advance.
- `ROADMAP.md:24` / `REQUIREMENTS CALL-04`: "Examples and services ship
  sgns_config.json matching their current hardcoded defaults (full-node/
  **processor per existing flags**)" — the deliverable meant to make the flag
  explicit shipped only `{"node_type": "Light"}` (services/sgns_config.json);
  the key was dropped in execution, so the ceremony generator
  (e2e/topology.py `_sgns_trust_payload`) had nothing to copy and the C++
  default (true) filled the gap silently.

Rationale existed and was sound for SDK embedders; the gap was between the
plan's intent ("ship explicit processor config") and execution (key omitted),
amplified by the C++ missing-key default.

## ROOT CAUSE RESOLVED (2026-12-17 19:30) — `is_processor` defaults to true

**The entire chain collapses to one config default.** `GeniusNode.cpp:324/426`:
`isprocessor_` member-inits and config-defaults to **true** when the
`is_processor` key is absent from `sgns_config.json`. None of the staged
configs (nor, presumably, the server's) carry the key → every "non-processor"
node silently runs the full grab machinery: `GeniusNode.cpp:1482` gates
`StartProcessing()` on `isprocessor_`, which starts `ProcessingServiceImpl`
(`Listen + SendChannelListRequest`, 3s timeout loop, `HandleRequestTimeout →
EnqueueSubTasks → GrabTask → LockTask → GlobalDB::Put`).

**Fix applied (config-only, no rebuild):** `"is_processor": false` added to
all five `~/staging/node*/sgns_config.json` (originals backed up in
`~/staging/backup-sgns-config-20261217/`). Fleet restarted — measured:

- DB growth: **0/0/0/5/7 MB per 90s** (was 11MB/90s on a 2-node mesh; 5-node
  carousel previously ~30 writes/s/node). nodes 4-5 deltas = one-time
  post-restart catch-up, not loop churn.
- RSS: **209-907 MB stable** (was 1.4-5.5GB climbing to OOM).
- System: 9.8Gi used / 20Gi available; watchdog silent.

**Server remediation:** add `"is_processor": false` to the five server
nodes' sgns_config.json — same effect, no binary change. Product hardening
follow-ups (any of which also help): require the key explicitly or flip the
default for wallet/validator deployments; no-write-on-no-change in
GrabTask/LockTask; delta broadcasts; bound m_pending_messages.

## Fleet posture after eval
- All five nodes UP as non-processing (is_processor=false), READY, correct
  genesis head, under the 4GB watchdog. Stop before builds:
  `systemctl --user stop sgns-staging-node@{1..5}`; start after.
- Change-gate edit in SuperGenius/src/crdt (CrdtDatastore::Broadcast) is
  UNCOMMITTED per operator choice; harmless standalone improvement (gates
  unchanged-set heartbeats) — the running binary includes it.
- For processing-node tests later: set `"is_processor": true` on the intended
  worker node(s) only.

## Fleet operations (this box)
- Units: `systemctl --user {status|start|stop|restart} sgns-staging-node@{1..5}`
- Logs: `journalctl --user -u sgns-staging-node@N -f` (STATUS lines)
- Env: `~/.config/geniussdk/{common.conf,nodeN.conf}`; keyring: `~/.local/share/keyrings/`
- NOTE: Linger=no — units stop if the user session ends (`loginctl enable-linger fuu`, needs sudo)
