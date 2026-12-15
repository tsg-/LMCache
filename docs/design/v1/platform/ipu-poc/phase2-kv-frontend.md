# Phase 2 KV frontend on the target: zc_poc, open-source options, and a Mooncake-compatible target

Status: draft for discussion, 2026-12-13. Reflects the Fable and Gemini Neon
reviews and Astra rounds 1 and 2. Reader: the IPU KV-cache PoC team,
deciding what to build next for Phase 2.
Diagrams: [phase2-mooncake-datapath.svg](diagrams/phase2-mooncake-datapath.svg),
[phase2-zero-copy-lmcache-target.svg](diagrams/phase2-zero-copy-lmcache-target.svg).

## Requirements

Phase 2 (the "KV over RDMA, key to LBA mapping on the target" slide) asks for:

- **R1, key to LBA on the target:** a KV service on the target Xeon maps
  keys to NVMe locations; GPU nodes get and put by key.
- **R2, one shared copy:** one index for the pod, so one stored prefix
  serves every GPU node.
- **R3, zero-copy buffers on the target:** the RDMA landing buffer and the
  NVMe DMA buffer are the same pages, and the CPU never copies payload. R3
  has two parts, scored separately below:
  - **R3a, same-page DMA.** The NIC and the NVMe device DMA the same pages.
    A direct-I/O path can have it. Buffered file I/O copies through the page
    cache and does not.
  - **R3b, the hand-off.** The frontend and the block service (blkd) are
    separate processes, and the claim is that payload crosses that boundary
    by descriptor, with no copy. zc_poc tests the claim with one hugepage
    memfd pool, registered once with `ibv_reg_mr` and passed with
    `SCM_RIGHTS`. Those are PoC mechanisms; a production block service may
    share its buffers differently.
- **R4, supported RDMA ops:** the wire uses only operations the Falcon RC
  QPs on the rig accept: SEND, RDMA WRITE and RDMA READ (see Constraints).

The slide also lists what to verify first: the wire protocol (NVMe KV command
set, or RDMA KV over NIXL) and target CPU and DRAM per GB/s, with DDIO.

## Decision

1. Answer "target CPU and DRAM per GB/s, with DDIO" with a minimal zc_poc,
   measured against two controls: a PCM baseline of the kernel nvmet-rdma
   target on the same socket, IPU and namespaces (Plan step 1), and the same
   frontend with storage submission in-process, which isolates the process
   boundary.
   No open-source KV store meets R1 to R3 with write-through to NVMe and
   control over pool residency, so none can produce that number directly.
2. Run Mooncake Store 0.3.14 with SSD offload, unchanged, as the
   product-shaped baseline. It is installed on the rig and is the only
   surveyed store that runs over Falcon at line rate today. That line rate
   is DRAM to DRAM (Measured baseline).
3. Do not build a Mooncake-wire-compatible target from scratch (option A).
   Of the other Mooncake options (Part 2), B and C1 keep NVMe behind DRAM,
   and:
   - The existing `NOF_SSD` tier (option C2, 5 to 8 person-weeks) is a
     block-path comparison: the target never receives a key and has no
     frontend to hand off to a block service.
   - A target-served NVMe-primary replica (option D, 12 to 20 person-weeks
     for a prototype) is the Mooncake route to a Phase 2 frontend.
4. Keep a headless LMCache server on the target as the other product
   candidate. It is not the measurement vehicle.

DRAM traffic per payload byte is evidence, not proof, because DDIO and cache
residency move it: a path with no copy is not pinned at 2x, and a copy need
not show 4x. The zc_poc measurement controls (Part 1) cover that gap. The
kernel nvmet-rdma target, measured in step 1 (Measured baseline), already
shows 0.11 to 0.32 DRAM bytes per payload byte at line rate when the
initiator keeps 32 MiB in flight, and 0.69 to 1.33 at 128 MiB. Bytes in
flight, set here by the initiator queue depth, are the residency knob, so
zc_poc has to match that DRAM curve at equal bytes in flight and be judged
on CPU per byte and on what the hand-off adds, not on getting under 2x.

## Constraints

- **Falcon QPs.** Every run uses the default (ordered) Falcon RC QPs on a
  single path. They accept every operation the designs below need:
  single-packet control SENDs, and multi-packet RDMA WRITEs and READs
  (Mooncake reads in 64 KiB slices by default, and kernel nvme-rdma host
  writes work, which the target serves with multi-packet READs).
  Assumptions: multipath, when enabled, keeps these ordered-QP semantics,
  so the operations above stay valid; no design here uses unordered QPs.
- **Transports on the rig.** The Mooncake Transfer Engine (raw verbs, TCP
  handshake) works at line rate. UCX `rc_verbs` failed in the one
  configuration tested (AE 0x705 and 0x20e) although perftest passes every
  verbs op, so NIXL over UCX fails; other NIXL backends are untested.
  libfabric is not installed. Kernel nvme-rdma and nvmet-rdma work.
- **Target host (mmgt).**
  - IOMMU off, and `nvme poll_queues=0`. Without IOPOLL, NVMe completions and
    io_uring task work run in IRQ and softirq context, often on other cores.
    A driver reload to enable polling would drop the exports.
  - **Corpus rule.** The NVMe drives hold the benchmark corpus and are
    exported by nvmet. Binding a drive to SPDK detaches it from the kernel
    and drops its exports, but leaves the media intact. A raw write to
    occupied LBAs destroys corpus data. No step writes (baseline, offload
    filesystem, zc_poc PUT or C2) until a disposable namespace or an
    exclusive preallocated direct-I/O file exists (writable scratch, below).
    Both runners refuse a write workload unless it names its devices and
    lists each in `DISPOSABLE`, and `zc_frontend --allow-write` refuses a
    device that is held (md, dm), mounted or exported by an enabled nvmet
    namespace.
  - irdma limits: `max_qp_rd_atom` 64, `max_qp_wr` 4063, `max_sge` 14, max
    inline 216 B, and one MR page size per MR (4 KiB, 2 MiB or 1 GiB).
  - Placement: IPU1 (`rocep141s0f0`) and IPU2 (`rocep192s0f0`) and drives
    nvme3, 7, 9 to 14 are on node 1; IPU3 (`rocep13s0f0`), IPU4
    (`rocep69s0f0`) and drives nvme6, 8, 15 to 20 are on node 0.
  - Writable scratch: the mmgi5 slices of the IPU2 drives (`nvme10n3`,
    `nvme12n3`, `nvme13n3`, `nvme14n3`), disabled in nvmet; the mmgi5 md0 on
    them is destroyed (restore notes in mmgt
    `/root/zc_poc/RIG_CHANGES.log`).

## Measured baseline (2026-12-13, one target IPU)

| Path | Tool and shape | Result | Logs |
|---|---|---|---|
| LMCache `mooncake_te` channel | `lmcache.tools.transfer_channel_benchmark`, one transfer of 1024 x 1 MiB, 16 QPs per endpoint | 359 Gb/s read and write | mmgi1 and mmgt `/root/kvbe/tcb_*.log` |
| Same | 16384 x 64 KiB per transfer | 90.6 read, 85.4 write Gb/s (about 5.8 us per object) | same |
| Same | above about 3000 x 1 MiB per transfer | falls to 182 Gb/s at 4000 | same |
| Native Mooncake store, Python API, DRAM replica | `kvbe/mc_bench.py`, `batch_put_from`/`batch_get_into`, batch of `min(64, 16 MiB / size)` objects (64 at 64 KiB, 16 at 1 MiB; both in the logs), 8 GiB corpus, 16 QPs | 1 MiB PUT about 370, GET 364 Gb/s; 64 KiB GET 338 Gb/s and PUT 246k objects/s at 32 threads (130k at 16) | mmgi1 `kvbe/mc_qp*.log` |

**Kernel nvmet-rdma target, read-only (Plan step 1).** mmgi0 to mmgt IPU2
(`rocep192s0f0`, 200.0.6.2, socket 1, chosen because its log shows no errors
since boot), fio `--readonly` O_DIRECT random reads on the 4 namespaces
behind it (mmgt `nvme10n1`, `nvme12n1`, `nvme13n1`, `nvme14n1`, also socket
1), 60 s per cell. Target counters come from the mmgt PCM node_exporter
collectors (every sample in every cell valid) and `/proc/stat`, minus an
idle cell. Payload is the target block-layer read rate, which matches fio
within 0.3%. Scripts: `scripts/ipu-poc/zc_poc/baseline/`; data: mmgt and
mmgi0 `/root/zc_poc/baseline-20261213-1628{,-1632-inflight}`.

| Size | Bytes in flight (initiator) | Payload (Gb/s) | DRAM read / write per payload byte | PCIe write LLC hit | PCIe read LLC hit | Socket 1 cores per 100 Gb/s |
|---|---:|---:|---:|---:|---:|---:|
| 64 KiB | 32 MiB | 347.2 | 0.00 / 0.10 | 90% | 100% | 1.09 |
| 64 KiB | 128 MiB | 348.7 | 0.00 / 0.68 | 33% | 100% | 1.12 |
| 1 MiB | 32 MiB | 373.9 | 0.11 / 0.20 | 79% | 90% | 0.59 |
| 1 MiB | 128 MiB | 374.2 | 0.59 / 0.74 | 27% | 44% | 0.60 |

PCIe write is the NVMe DMA into target memory, and PCIe read is the IPU
reading it out; each is about 1.0 to 1.1 bytes per payload byte. Socket 0
adds 0.05 to 0.07 cores per 100 Gb/s and no DRAM traffic. Target CPU is
almost all system and IRQ time (nvmet and NVMe completions). Throughput does
not change between 32 MiB and 128 MiB in flight. Writes are measured on
disposable media below.

**zc_poc GET, same path and namespaces (Plan step 3, GET only).** zc_frontend
on core 65, blkd workers on cores 67 to 73, 1 GiB hugetlb pool bound to
node 1, LIFO slots, 4 QPs, zc_client on mmgi0, 60 s per cell, 1000 CRC
verify reads per cell (all matched). CPU is occupied cores from
`/proc/stat` on socket 1, the same accounting as the nvmet rows, so each
busy-polling thread counts as a full core whether or not it has work. The
poll-loop work time (frontend plus blkd loops that found work, plus IRQ and
softirq) is shown in parentheses: it is what adaptive polling could bring
occupied CPU down to, not a measured result. Every cell had 8 to 10 valid
PCM samples. Code: `scripts/ipu-poc/zc_poc/`; data: mmgt
`/root/zc_poc/rig-20261213-2242` and `rig2-20261213-2252`.

| Size, bytes in flight | Mode, blkd workers | Payload (Gb/s) | DRAM per payload byte | Occupied cores per 100 Gb/s (poll-loop work) | nvmet at the same in flight |
|---|---|---:|---:|---:|---|
| 64 KiB, 32 MiB | ipc, 1 | 277.0 | 0.28 | 0.63 (0.56) | 347.2 Gb/s, DRAM 0.11, 1.08 cores |
| 64 KiB, 32 MiB | ipc, 2 (run twice) | 371.5, 372.1 | 0.17, 0.18 | 0.76, 0.74 (0.80) | |
| 64 KiB, 32 MiB | inproc, 2 | 371.6 | 0.47 | 0.77 (0.80) | |
| 64 KiB, 32 MiB | ipc, 4 | 372.3 | 0.17 | 1.27 (1.00) | |
| 64 KiB, 128 MiB | ipc, 4 | 372.3 | 1.60 | 1.27 (0.99) | 348.7 Gb/s, DRAM 0.69, 1.12 cores |
| 1 MiB, 32 MiB | ipc, 1 (run twice) | 373.6, 373.5 | 0.47, 0.48 | 0.49, 0.48 (0.04) | 373.9 Gb/s, DRAM 0.32, 0.60 cores |
| 1 MiB, 32 MiB | inproc, 1 (run twice) | 373.6, 373.7 | 0.19, 0.19 | 0.47, 0.48 (0.04) | |
| 1 MiB, 128 MiB | ipc, 1 | 373.9 | 1.58 | 0.49 (0.04) | 374.2 Gb/s, DRAM 1.33, 0.60 cores |

One blkd worker caps 64 KiB at about 525k reads/s (one core submitting
NVMe reads through io_uring); two reach line rate. On occupied CPU, zc_poc
GET at line rate uses about 30% less than nvmet at 64 KiB with 2 workers and
about 20% less at 1 MiB; with 4 workers it uses more. At 1 MiB the two
polling threads are almost all spin: poll-loop work is 0.04 cores per
100 Gb/s. Where the poll-loop work sits above the occupied figure (the
2-worker rows), the TSC split classifies some kernel submission time as
work, so treat the work column as an approximation. DRAM traffic again
follows bytes in flight. The ipc and inproc DRAM figures differ
reproducibly, in opposite directions at 64 KiB and 1 MiB (unexplained), so
the process boundary shows no consistent DRAM cost; at 64 KiB ipc and
32 MiB in flight zc_poc is within 0.07 of nvmet.

**zc_poc PUT against nvmet random writes (writes, disposable media).** Both
on the same 4 namespaces: mmgt `nvme10n3`, `nvme12n3`, `nvme13n3`,
`nvme14n3`, the IPU2 slices of the mmgi5 md0, which these runs destroyed
(restore steps in mmgt `/root/zc_poc/RIG_CHANGES.log`). zc_poc PUT
is push: the client RDMA WRITEs into a granted slot, waits for its WRITE
CQE, then commits; the key is readable only after the NVMe write completes.
Every cell passed 1000 write-then-readback checks. The nvmet cells are fio
`randwrite` from mmgi0, connected to those namespaces only for the run; the
kernel target pulls the payload with RDMA READ. Data: mmgt
`/root/zc_poc/put-20261213-2314` and `baseline-write-20261213-2325`.

| Size, bytes in flight | zc_poc PUT (Gb/s) | nvmet write (Gb/s) | DRAM per payload byte, zc / nvmet | Occupied cores per 100 Gb/s, zc (poll-loop work) / nvmet |
|---|---:|---:|---:|---:|
| 64 KiB, 32 MiB | 127.0 (ipc, 2 workers) | 134.1 | 0.21 / 0.36 | 2.23 (1.00) / 1.88 |
| 64 KiB, 32 MiB | 129.8 (inproc) | | 0.39 | 2.13 (1.00) |
| 64 KiB, 128 MiB | 132.9 | 130.4 | 1.07 / 1.75 | 2.08 (1.03) / 2.13 |
| 1 MiB, 32 MiB | 122.9 (ipc, 1 worker) | 120.8 | 0.42 / 0.36 | 1.51 (0.01) / 0.80 |
| 1 MiB, 32 MiB | 127.5 (inproc) | | 0.23 | 1.38 (0.02) |
| 1 MiB, 128 MiB | 133.1 | 116.1 | 1.04 / 1.58 | 1.33 (0.03) / 0.83 |

Both paths are bound by the drives at 116 to 134 Gb/s, so the comparison is
at equal throughput, not at line rate. At that rate the polling threads
cost as much as at line rate, so zc_poc PUT occupies about the same CPU as
nvmet at 64 KiB and up to about twice as much at 1 MiB; its poll-loop work
is about half of nvmet at 64 KiB and near zero at 1 MiB, which is the room
adaptive polling would have to recover. DRAM traffic is 30% to 40% lower
than nvmet at 128 MiB in flight. The IPC hop again shows no consistent DRAM
cost.

The cells above ran before keys were made immutable and before timed PUTs
carried a per-block key stamp. On the current code (2026-12-14, mmgt
`put2-20261214-1551` and `get3-20261214-1555`) the 32 MiB cells repeat
within a few percent: PUT 64 KiB 130.0 Gb/s, DRAM 0.21, 2.16 occupied cores
per 100 Gb/s; PUT 1 MiB 127.6 Gb/s, 0.44, 1.41; GET 64 KiB 372.0 Gb/s, 0.17,
0.75; GET 1 MiB 373.7 Gb/s, 0.46, 0.48. About a quarter of the timed PUTs
drew a key already stored, got EXISTS and moved to another key. PUT
verification now reads back a uniform sample of 1000 keys acknowledged
during the timed run, without rewriting them, and checks each block stamp
and the target CRC: all matched.

A second rerun on the final code (mmgt `put3-20261214-1618`,
`get4-20261214-1621`) draws PUT keys from a random permutation, so no PUT
hit a stored key, and keeps blkd counters per thread. PUT fell to
109.1 Gb/s (64 KiB) and 104.7 Gb/s (1 MiB) because the drives slowed: fio
random writes run locally on the same four namespaces at the same bytes in
flight now reach 112.7 Gb/s, after the day's writes. PUT therefore stays
drive-bound, and its occupied CPU per byte rises (2.65 and 1.74 cores per
100 Gb/s) because the two spinning threads move fewer bytes; DRAM per byte
is unchanged (0.20 and 0.42). With per-thread counters, 4-worker GET
poll-loop work fell from 0.82 to 0.75 cores per 100 Gb/s (2 workers: 0.68),
so the shared-counter contention cost little; occupied CPU is unchanged.
The same 4-worker cell showed 0.45 DRAM bytes per payload byte against 0.17
in the earlier run, an unexplained swing of the same kind as the
process-versus-thread difference.

Every other row is DRAM to DRAM. A Mooncake PUT is acknowledged when the DRAM
replica is written and the GET reads that replica back, so the store row is
not an SSD result and not a cold GET. No surveyed candidate has shown a
keyed PUT and a cold GET through NVMe over Falcon.

The 64 KiB cap and the large-batch collapse of the LMCache channel are
probably on the client, not the target. The benchmark server is idle after
it sends its catalog, and the Mooncake 0.3.14 binding lacks
`batch_transfer_check_status`, so `mooncake_te_impl.py` falls back to one
Mooncake batch per object and polls each batch from Python. The source shows
that this per-object path exists, not that it caused the collapse. The
0.3.14 `get_batch_transfer_status` cannot stand in without a waiter thread:
it busy-waits until every batch completes or times out and frees the batch
IDs (`TransferEnginePy::getBatchTransferStatus`), while `query_status` must
return immediately. Until the same workload is rerun on a Mooncake build
that has `batch_transfer_check_status`, the client-side cause is a
hypothesis and these numbers should not be used against LMCache.

The native 64 KiB PUT rate doubled from 16 to 32 threads, so 246k objects/s
may not be a cap. One master RPC per key is not the limiter: the Mooncake
batch path issues one BatchPutStart per call, and the LMCache connector
keeps each batch as one call (`choose_num_tiles` returns 1).

## Part 1: open-source frontend options

"Initiator" says who posts the RDMA data op. The fit column scores R3a and R3b
separately; only zc_poc exercises R3b. "By source" means read, not run.

| # | Option | Phase 2 fit | RDMA on Falcon | NVMe path, target zero copy | Initiator | Benchmark that drives it unchanged | LMCache adapter |
|---|---|---|---|---|---|---|---|
| 1 | Mooncake Store 0.3.14 + SSD offload | R2; R3a fails on write (buffered or bounced) | Transfer Engine, works | Files on a local filesystem, written asynchronously from the DRAM segment by one heartbeat thread, so no backend is write-through. By source: the bucket backend (the default) opens write files as `PosixFile` in every build and writes them buffered; its `memcpy` loop is in a `UringFile` branch that writes never enter. The offset-allocator backend opens its data file O_DIRECT when `USE_URING` and `use_uring` are set, but each record starts with a 24 B header iovec, so `UringFile::vector_write` fails its alignment test and copies the record into a bounce buffer. Read-back is staged through a registered buffer | Client: PUT WRITE, GET READ in 64 KiB slices | `transfer_engine_bench`, `stress_cluster_benchmark.py`; `lmcache bench l2` after the SDK build | `mooncake_store` (SDK build, Part 2) |
| 2 | LMCache MP server on the target | R1; R3a on PUT proposed, unverified; R2 only while the object is in target L1 | `mooncake_te` works; NIXL over UCX fails | raw_block, or fs_native with `use_odirect: true`, DMA from the target L1: same pages by source, with the registered L1 allocation, direct-I/O setting and device DMA addresses unchecked on a target. fs_native is buffered by default, and `FSConnector` also writes buffered when the length is not a block multiple. Read-back from target L2 missing | Client: PUT WRITE, GET READ | `transfer_channel_benchmark` (transport only) | `p2p` |
| 3 | zc_poc | R1, R3a, R3b, R4 | Raw verbs (`scripts/ipu-poc/zc_poc`) | io_uring fixed buffers on raw namespaces, same pages as the MR | Target WRITE for GET, client WRITE for PUT | Own client only | None |
| 4 | DAOS | R1, R2, R3a by design | Not tested on Falcon. Mercury needs libfabric (not installed) or UCX (see Constraints) | SPDK blobs; bulk RDMA lands in an SPDK DMA buffer that feeds NVMe directly | Target: update is an RDMA READ | `daos_perf`, IOR DFS, fio `dfs` | None |
| 5 | 3FS | R2; R1 natively only; R3a by source for aligned I/O | Own verbs stack, untested on Falcon | XFS chunk files. At `e23f2af4` the chunk store opens an O_DIRECT FD and writes through it when buffer address, size and offset are aligned (`ChunkFileView.cc`). Bulk PUT pulls into a registered buffer and bulk GET passes the storage-read buffer to RDMA WRITE (buffer flow not rechecked) | Target: writes pulled by READ | fio `hf3fs_usrbio` | `hf3fs`; `Hf3fsConnector::key_to_path` maps key to path on the client, so R1 is lost |
| 6 | Valkey large-object module | R1, R2; R3a by source | libfabric EFA or TCP emulation only | XFS with io_uring O_DIRECT. At `5f10fa11` a promotion reads NVMe into the DRAM-pool buffer that the RDMA WRITE then serves, so promotion adds no CPU copy (not rechecked beyond `engine.rs`) | Target: `BLOB.RDMA_SET` READ, `BLOB.RDMA_GET` WRITE | `bench.sh`: a TCP storage benchmark (`BLOB.TCP_GET` returns a size, not the payload) | `valkey` (`transport: rdma`) |
| 7 | SPDK NVMe-oF target or kernel nvmet-rdma | R3a; not keyed, so no R1 or R2 (Phase 1B shape) | Kernel target works; SPDK untested | Reference zero-copy block target | Target READ above the in-capsule size | fio, bdevperf, `lmcache bench l2` raw_block | `raw_block` |
| 8 | InfiniStore | Fails R1 (DRAM only) | Verbs, untested on Falcon | None | Target: PUT READ, GET WRITE | Own client | None |

Not viable:

- **Core Valkey RDMA:** it is not limited to EFA (the large-object module
  is), but it is DRAM-only and copies on send and receive (`src/rdma.c`).
- **Kvrocks, Aerospike:** TCP only, and the engines rewrite data (from memory,
  unverified).
- **NIXL storage plugins and Dynamo offload backends:** client libraries with
  no target KV service.
- **NVMe KV command set** (xNVMe, Mooncake `nvme_kv` and `shared_nvme_kv`):
  needs KV-namespace devices. Whether our Gen5 drives expose the KV command
  set is unverified.

NVIDIA GUSLI (Apache-2.0, v0.04) is prior art for the frontend-to-blkd hop:
a client and a block server sharing memory with no copy. Whether its buffers
can be registered with `ibv_reg_mr` is unverified.

### Is LMCache on the target the better frontend?

It is not the better choice for the measurement. As a product path, it is a
peer of Mooncake.

- **Measurement: no.** The object lands in a large L1, and the store
  controller writes it to L2 later, so pool residency is not a knob. In a
  real deployment, target CPU per GB/s would include the P2P reserve and
  finish RPCs, the store controller and the GIL, which zc_poc leaves out.
- **Product: a peer of Mooncake.**
  - For: one codebase on both ends, fs_native at fio parity on the rig
    (2026-08 and 2026-11 runs, not repeated for this doc), and no master in
    the PUT path.
  - Against: GET from target NVMe does not exist yet, GET is a client READ,
    and the transfer channel needs re-measuring after the batch-status fix.
  - Enabling target L2 needs more than a tag change:
    - `p2p_lookup_and_lock` in
      `lmcache/v1/multiprocess/modules/p2p_controller.py` passes
      `allowed_l2_memory_tags=frozenset()`.
    - The fix must allow only local storage tags, not peer P2P tags, or
      lookups can loop between peers.
    - An L2 hit pays the `PeriodicEventNotifier` re-poll (5 ms default)
      while `p2p_query_lookup_results` returns `None`.

### zc_poc: the minimal version

The design agreed on 2026-12-10 has three processes:
- a client on the GPU node;
- a frontend on the target (raw verbs, a DRAM key index, one polling thread
  per socket);
- zc_blkd (io_uring `READ_FIXED`/`WRITE_FIXED` on raw namespaces).

They share one memfd that holds the slot pool and the SPSC rings. Keep the
separate zc_blkd process and the `SCM_RIGHTS` hand-off, because the
cross-process hop is the hand-off claim under test. Build zc_blkd so that
it can also run as a thread inside the frontend, on the same pool and rings.
Both modes keep the rings and the descriptor exchange, so with matched
pinning and queue depth their difference is the incremental cost of the
process boundary, not the total cost of the hand-off. The nvmet baseline
cannot isolate either.

Build only this:

- One socket, one IPU, one client, one 1 GiB hugetlb memfd.
- A hash index over a preloaded corpus, so that the index lookup cost is in
  the CPU figure. The index is volatile: a restart rebuilds it from the
  corpus and drops PUT keys.
- GET first, then push PUT to scratch storage that satisfies the corpus
  rule.
- A sweep over pool size (1 MiB to 1 GiB) and slot reuse order (LIFO and
  FIFO), at 64 KiB and 1 MiB objects, with queue depth bounded by pool size
  divided by object size. At 1 MiB objects a 1 MiB pool allows only queue
  depth 1, far below what 400 Gb/s needs, so the small-pool points measure
  residency, not throughput. Compare points only at equal achieved depth.
  Start small, because DDIO write-allocate is confined to the IIO LLC ways
  (2 by default, unverified on mmgt).
- Per point, record:
  - Gb/s, achieved depth and slot stalls;
  - system-wide core cycles, including kernel IRQ and softirq time (`perf
    stat` or PCM), for both the target and the client. Busy versus idle TSC
    inside the poll loops alone would miss the NVMe completion work;
  - pcm-memory DRAM read bytes and DRAM write bytes, each per payload byte,
    so DMA writes, writebacks and read misses can be told apart;
  - PCIRdCur on the IPU port for GET and on the NVMe root ports for PUT,
    with pcm-iio LLC hit and miss counters, since PCIRdCur alone counts
    every coherent read whether it hits the LLC or not;
  - NIC and NVMe byte counters, to check them against payload bytes.
- Measurement controls:
  - subtract the traffic of an idle system from every DRAM figure;
  - run one point with a deliberate `memcpy` of each payload, to show what a
    copy looks like in these counters;
  - verify payload contents outside the timed interval.

Protocol, three messages:

- **GET:** client SEND (one packet) with key and destination address. The
  frontend reads the value from NVMe into a slot, RDMA WRITEs it into the
  client buffer, holds the slot until every WRITE CQE succeeds, and only
  then sends a completion SEND.
- **PUT:** client SEND reserve, frontend replies with a slot address (the
  reply is the credit), client RDMA WRITEs into the slot, waits for every
  WRITE CQE, then sends a commit SEND. The frontend submits the NVMe write,
  publishes the key after the full-length NVMe completion, and then
  acknowledges. Keys are immutable: a reserve for a key that is stored or
  being written gets EXISTS, so two writes never race on one extent and a
  stored key is never overwritten under a reader. Timed PUTs stamp each
  4 KiB block with its key, and verification reads back a sample of keys
  acknowledged during the run. The client draws PUT keys from a random
  permutation of its key range, so each key is new until the range is
  exhausted while the LBAs stay random.
- **Flow control:** every reply returns one request credit; requests stay
  one packet; when the pool is empty the frontend answers BUSY at once.
  There is no lease timeout on a granted slot in the PoC.

Both directions assume that a successful RDMA WRITE completion means the
payload is in the receiver memory before the following SEND is processed,
which holds on ordered RC QPs. The verify pass checks payload contents, not
only completion status.

The client is a standalone load generator, not a library. Its GET and PUT
map onto the get and set calls of the `ConnectorBase` contract
(`csrc/storage_backends/connector_base.h`), so a native-connector L2 adapter
could wrap the protocol later and let `lmcache bench l2` drive it; that
adapter is not built.

What the PoC documents rather than solves:

- **Stale rkey.** One pool MR means one rkey for the whole pool, so any
  connected client can write any slot it learns about. The PoC has one
  trusted client and never times out a granted slot. A product needs
  memory windows or per-client pools, and slot timeouts that tear down the
  connection before reuse.
- **io_uring buffer rules.** Register the memfd with plain
  `io_uring_register_buffers`, one fixed-buffer index per 1 GiB chunk (the
  per-iovec limit). I/O lengths must be LBA multiples, and a padded tail
  must not leak stale bytes.
- **Deferred to a product:** index persistence, eviction, and integrity that
  does not touch payload on the CPU (NVMe PI or LCE CRC).

Cut from the agreed design: gen/refcnt and overwrite, RAID0 inside an object
(place whole objects and stripe across them), the WRITE_WITH_IMM variant,
index commit for a null-sink PUT, and multi-socket. Do not lift the xFile
`uring_ctx.cpp` fixed-buffer code: it is built around DMABuf registration
(`IO_REGBUF_TYPE_DMABUF`, `IORING_RSRC_UPDATE_EXTENDED`), while zc_poc needs
host-memory registration, which is about 20 lines.

Scaling to four IPUs later: a shard is (socket, IPUs, namespaces, pool,
poller). Register the same pool on each irdma device under its own PD.
Clients route by key to an IPU on the socket that owns the data, because
cross-socket DMA distorts the PCM result.

Speaking an existing wire protocol is not worth it for the PoC. The LMCache
P2P RPCs map well (`P2P_RESERVE_WRITE`/`P2P_FINISH_WRITE` is push PUT), but
they would put gRPC and the Mooncake Transfer Engine inside the frontend,
and GET would become a client READ.

## Part 2: what a Mooncake-compatible target costs

Source: kvcache-ai/Mooncake tag `v0.3.14` (2026-11-03, matches the rig
wheel), cross-checked at HEAD `f6efa278` (2026-12-13). HEAD differs from the
tag by about 268k added lines. Estimates come from reading source and docs;
nothing was built. They assume one target, one experienced C++ and RDMA
engineer, a working rig, cache-style restart behavior, and integration and
failure tests. They exclude four-IPU scaling, high availability, production
qualification, upstream review time, and the blkd interface, which is
unverified.

**With the adapter and the stock master and store unchanged, NVMe can only
sit behind DRAM.** The LMCache connector
(`csrc/storage_backends/mooncake/connector.cpp`) calls `RealClient`
`batch_put_from`, `batch_get_into`, `batchIsExist`, `batchRemove` and
`register_buffer`, and passes no `ReplicateConfig` in `do_batch_set` or
`do_single_set`. The default (`replica_num=1`, `nof_replica_num=0`) always
yields a MEMORY replica: the client RDMA WRITEs into a DRAM segment mounted
by a store node and RDMA READs it back on GET. A stock store node cannot
change that, so NVMe is an asynchronous tier behind a DRAM landing pool.
Only a reimplemented master (option A) can stage values differently behind
the same wire.

**What already exists.**

- **`NOF_SSD` replica type** (present at v0.3.14, build flag `USE_NOF`,
  default OFF). It is a block path:
  - The master allocates byte extents on NVMe-oF namespaces registered from
    SSD pool nodes.
  - The client is an SPDK NVMe-oF initiator. It converts the extent to LBAs
    and issues NVMe read and write commands (`nof/spdk_initiator.cpp`), so
    the target never receives a key.
  - The SSD pool node runs a stock SPDK `nvmf_tgt`, set up by
    `python/mooncake/spdk_tgt_create.py`. `NoFRegisterClient::set_register`
    takes any NQN, namespace, address and byte range, so a kernel nvmet-rdma
    export of a dedicated namespace could be registered instead
    (interoperability unverified, Plan step 4).

  NVMe-as-home needs `replica_num=0, nof_replica_num=1`, which the master
  accepts. With `replica_num=1, nof_replica_num=1`,
  `DetermineReplicaWriteMode` returns `FLEXIBLE_DUAL_REPLICA`: the PUT
  succeeds when either transfer completes, and GET prefers the MEMORY
  replica when it exists. The Mooncake NVMe-oF deployment guide notes that
  the LMCache connector does not forward this setting (section 6.2).
- **Aligned direct writes at HEAD** (`aligned_direct_write` in the bucket
  backend, absent at v0.3.14). Slices that start on an alignment boundary go
  to O_DIRECT as they are, which may remove the CPU copy from the offload
  of aligned values. It is not the rig version, it stays DRAM-first, and
  the LMCache GET stays a client READ. Testing it means upgrading the store
  node that owns the offload, with the client and a matched master.

| | A: reimplement master + store | B: custom store node, stock master and client | C1: new storage backend in a fork | C2: existing NoF tier | D: NVMe-primary, target-served replica (prototype) |
|---|---|---|---|---|---|
| Estimate (person-weeks) | 14 to 22 | 8 to 12 | 6 to 10 | 5 to 8 | 12 to 20 |
| Phase 2 fit | R1, R2; R3a depends on the staging design | R2; NVMe behind DRAM, so R1 and R3a cover the offload only | Same as B | R2; R1 in the master only; R3a, no R3b | R1, R2 intended; R3a and R3b to demonstrate with the shared-pool mock |
| LMCache changes | None | None | None | Connector and L1 configuration (below) | Connector selects the replica type |
| Where values live | NVMe, staged into a slot on GetReplicaList | DRAM segment, async to NVMe | DRAM segment, async to NVMe | NVMe; the master maps key to extent | NVMe; the target maps key to LBA |
| PUT acknowledged | After the staging design decides | Before the NVMe write | Before the NVMe write | After the NVMe write | After the NVMe write |
| GET data movement | Client READ | Client READ from a staging buffer | Client READ | Target RDMA WRITE (NVMe-oF read) | Target RDMA WRITE |
| PUT data movement | Client WRITE | Client WRITE | Client WRITE | In-capsule SEND or target RDMA READ | Client WRITE into a reserved slot |

Where the estimates go:

- **A:** a `coro_rpc`/`struct_pack` master subset (about 15 to 20 of the 81
  RPCs registered in `RegisterRpcService`, 4 to 6 weeks); Transfer Engine
  metadata and handshake (1 week linked, 3 to 4 reimplemented); slot
  allocator, NVMe engine and index (4 to 6); GET staging, where
  GetReplicaList blocks until the value is in a pinned slot held for the
  lease (2 to 3); rig tuning (3). The main risk is bit-exact compatibility
  with a fast-moving wire, with no upstream support.
- **B:** link `libmooncake_store`, mount the hugepage memfd pool with
  `Client::MountSegment`, and reimplement what `FileStorage` does: the
  offload heartbeat, `NotifyOffloadSuccess`, disk-replica eviction, and
  serving `batch_get_offload_object`. Only master flags change. The stock
  allocators (`OffsetBufferAllocator`, `CachelibBufferAllocator`) do not
  guarantee 4 KiB alignment of landing addresses, so unaligned heads and
  tails need a bounce or a master change. GET from NVMe costs two extra store
  RPCs (restore and release) per owner group in a batch.
- **C1:** a raw-NVMe `StorageBackendInterface` backend (the existing
  `nvme_kv` backend, about 4,400 lines, is the precedent), multi-threaded
  zero-copy offload from segment pages, and aligned allocation in the
  master. Less code than B and plausibly upstreamable, with the same
  DRAM-first semantics. Making GET a target WRITE adds 2 to 3 weeks and
  changes both ends.
- **C2:**
  - LMCache (1 week): build a `ReplicateConfig` in `do_batch_set` and
    `do_single_set`; add the replica keys to `_LMCACHE_ONLY_KEYS` in
    `mooncake_store_l2_adapter.py`, or the adapter forwards them to
    `setup_internal`; set `pad_buffers_to_alignment=True` on the adapter;
    run L1 with `--l1-use-hugepages`, `--shm-name ""`, `--no-l1-use-lazy`
    and a block-multiple `--l1-align-bytes`. L1 is not hugepage-backed by
    default, and then `RealClient::register_buffer_internal` logs a warning,
    returns OK, and NoF I/O to that buffer fails later.
  - Build (1 week): the SDK and the master with `-DUSE_NOF=ON` and SPDK
    22.05 or newer.
  - Bring-up (2 to 4 weeks): SPDK `nvmf_tgt` and the SPDK initiator over
    Falcon.
  - Alignment and tuning (1 to 2 weeks).
- **D:** master descriptor, placement and publish or revoke (2 to 3
  weeks); client dispatch and the LMCache adapter (2 to 3); target extent
  index, slots, NVMe completion and push GET (4 to 7); integration and rig
  validation (4 to 7). A storage backend plugin cannot supply the new PUT
  acknowledgement or wire contract, so the change spans all three
  components. The range covers a prototype on a pinned Mooncake version,
  with the exclusions above, and is the least certain of the five. The HEAD
  `SHARED_NVME_KV` path is precedent for the master and client changes, not
  for target slot lifecycle or IPC.

**Assessment of C2.** C2 is the Phase 1B data path (NVMe-oF over Falcon)
with a pod-wide index added, not a Phase 2 frontend:
- R2 holds: the master is one index for the pod.
- R1 holds only in the control plane. The master can run on the target
  Xeon, but the target itself serves NVMe commands, not keys.
- R3a holds and R3b does not apply. The SPDK target passes its registered
  hugepage buffers to the NVMe driver (unverified on the rig), so its target
  CPU and DRAM should match the step 1 baseline. No frontend runs on the
  target, so C2 gives no evidence about the hand-off to blkd.

Each GPU-node LMCache server carries SPDK, a hugepage environment and
`MC_NOF_WORKERS` polling threads, and each GET adds a master RPC.

C2 risks:

1. **The corpus rule applies.** Mooncake writes raw extents into whatever
   range is registered, so C2 needs a dedicated namespace or an accepted
   corpus rebuild. `spdk_tgt_create.py` also kills any running `nvmf_tgt`
   and runs SPDK `setup.sh`, which rebinds drives. With a `pci:` list it
   scopes `setup.sh` through `PCI_ALLOWED`; without one it discovers NVMe
   devices itself, and which mmgt drives that would take is unverified. A
   kernel nvmet export, if step 4 passes, needs no SPDK on mmgt.
2. **The SPDK target script misconfigures the transport.** SPDK behavior
   here is from the local checkout at `2d7acdc5`; the rig build is
   unverified.
   - `TRANSPORT_RPC_FLAGS` in `spdk_tgt_create.py` passes `max_io_size`
     (default 4096 B) as `-c` and `in_capsule_data_size` (default
     131,072 B) as `-i`, while SPDK (`python/spdk/cli/nvmf.py`) defines `-c`
     as `--in-capsule-data-size` and `-i` as `--max-io-size`. By those
     defaults the target would run a 4096 B in-capsule size and a 131,072 B
     max I/O size; no target was read back.
   - Swapping the flags is not a fix: SPDK rejects a `max_io_size` below
     8192 B (`lib/nvmf/transport.c`).

## Plan

| Step | Work | Answers | Gate |
|---|---|---|---|
| 1 | PCM and system-wide cycles on mmgt during an nvmet-rdma run restricted to one socket, one IPU and the namespaces zc_poc will use. Reads only; writes are added once the corpus rule is met | Kernel-target DRAM per byte and CPU per GB/s | Baseline for steps 2 to 4 |
| 2 | Mooncake 0.3.14 SSD offload on storage that satisfies the corpus rule, with the backend named in the result and forced SSD-only GETs, plus PCM. Count completed offload and NVMe bytes, not PUT acknowledgements | Product baseline on SSD: offload write rate, cold GET rate | Data for step 5 |
| 3 | Minimal zc_poc, GET then push PUT, pool-size and reuse-order sweep, with zc_blkd as a process and as a thread. Done: GET and PUT at 32 MiB and 128 MiB in flight, 1 GiB LIFO pool, process and thread. Not yet run: the pool-size sweep, FIFO reuse and the `--copy-payload` control (GET only), which are the tools for the unexplained process-versus-thread DRAM difference | Target CPU and DRAM per GB/s with DDIO, against step 1, and the incremental cost of the process boundary | The Phase 2 verify-first item |
| 4 | Mooncake `nof_worker_pool_bench --op=read` against existing kernel nvmet exports, several namespaces | SPDK initiator over Falcon without touching the drives. Mooncake binds one qpair and one worker per namespace, so a one-namespace run tests interoperability only. Compatibility with the kernel target is unverified | Whether the C2 comparison is worth a dedicated namespace, and whether it can use a kernel export |
| 5 | Choose the product path | | See below |

Step 5, the product path: LMCache on the target (with target L2 enabled)
is the existing candidate that keeps the key on the target. C2 is an
alternative only if a block wire with a master index is accepted in place
of R1 and the hand-off. D is the choice if a Mooncake product must serve
keys from the target.

## Open questions for the rig

1. Does Mooncake peer NIC affinity (`MC_NIC_PEER_AFFINITY`) express the rig
   cabling (a separate subnet per IPU)? `MC_TE_DEVICE` and `rdma_devices`
   already accept comma lists.
2. One memfd registered on four irdma devices and as io_uring fixed buffers
   in a second process: any pin or memlock limit?
3. `ibv_modify_cq` moderation on irdma.
4. Are the rig Mooncake wheel and master built with `USE_NOF` and
   `USE_URING`?
