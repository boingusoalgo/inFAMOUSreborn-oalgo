# ps3cap capture format (version 1)

One container format for every capture the harness takes: SPU job captures, replay results and
guest-memory snapshots. RSX command captures will use the same container (chunk tags reserved
below) when the renderer track starts.

All integers are little-endian. Every chunk starts on an 8-byte boundary.

## File header (16 bytes)

| Offset | Size | Field |
|---|---|---|
| 0 | 8 | magic `PS3CAP\r\n` |
| 8 | 4 | format version (1) |
| 12 | 4 | reserved (0) |

## Chunk

| Offset | Size | Field |
|---|---|---|
| 0 | 4 | tag, four ASCII bytes (`META`, `SPUR`, ...) |
| 4 | 4 | flags. Bit 0 = phase: 0 = input (state before), 1 = output (state after) |
| 8 | 8 | payload size in bytes (without padding) |
| 16 | n | payload, then zero padding to the next multiple of 8 |

Readers skip tags they do not know.

## Chunk tags

| Tag | Payload |
|---|---|
| `META` | UTF-8 JSON object. Always first. Holds `kind`, the producer, and kind-specific scalars |
| `SPUR` | SPU registers: 128 x 16 bytes, in the ps3recomp `u128` host layout (`_u32[0]` is the preferred slot, stored as a little-endian u32). `META.reg_layout` = `"ps3recomp-u128"` |
| `LS  ` | SPU local store, 262144 bytes, guest byte order |
| `EVTS` | Event log, see below |
| `MEMS` | Sparse guest memory: repeated records `u64 ea, u32 len, u32 reserved, len bytes, pad to 8` |
| `RSXF` | Reserved: RSX FIFO command words for one frame |
| `RSXS` | Reserved: RSX register state at frame start |

## Event log (`EVTS`)

Repeated records, each a 24-byte header followed by `size` data bytes padded to 8:

| Offset | Size | Field |
|---|---|---|
| 0 | 1 | kind |
| 1 | 1 | flags (bit 0 on `ATOM_WRITE` = the store was applied) |
| 2 | 2 | channel number, or the MFC command |
| 4 | 4 | data size in bytes |
| 8 | 8 | effective address |
| 16 | 4 | value (channel value, or `atomic_stat` after an atomic op) |
| 20 | 4 | reserved |

| Kind | Name | Meaning |
|---|---|---|
| 1 | `READ` | DMA GET: `size` bytes read from `ea` (data = the bytes) |
| 2 | `WRITE` | DMA PUT: `size` bytes written to `ea` (data = the bytes) |
| 3 | `ATOM_READ` | GETLLAR: 128 bytes at `ea` (data), `value` = atomic_stat after |
| 4 | `ATOM_WRITE` | PUTLLC/PUTLLUC: 128 bytes (data), `value` = atomic_stat after, flag bit 0 = applied |
| 5 | `CH_READ` | `rdch` of an external channel, `value` = what it returned |
| 6 | `CH_WRITE` | `wrch` to an external channel (mailboxes), `value` = what was written |
| 7 | `CH_COUNT` | `rchcnt` of an external channel, `value` = what it returned |

Only channels whose value comes from outside the SPU are logged (in-mailbox, signal
notification, decrementer, event status, machine status, out-mailboxes). Everything else is
recomputed by the code under test.

## SPU job capture (`META.kind = "spu_job"`)

Written by a capture build of the old port at the moment a WWS job returns to the policy module.

- input phase: `SPUR`, `LS  ` at job entry, `EVTS` = everything the job did, in order.
- output phase: `SPUR`, `LS  ` at job exit, `MEMS` = final value of every guest byte the job wrote.
- `META` scalars: `entry_pc`, `return_pc`, `host_depth`, `image_id`, `resident_ovl`, `policy_mode`,
  `int_enable`, `event_mask`, `event_status`, `srr0`, `atomic_stat`, `mfc_tag_mask`, `spu_id`,
  `spu_group_id`, `external_changes` (guest bytes another thread changed while the job ran; a
  capture with a non-zero count may not replay exactly).

## Replay result (`META.kind = "spu_job_result"`)

Written by a replay runner. Output phase only: `SPUR`, `LS  `, `MEMS`, and `EVTS` with the
writes and external channel traffic of the replay. `META.divergences` counts reads outside the
capture and exhausted channel or atomic queues: any non-zero value means the code under test
did something the captured job never did.

## Memory snapshot (`META.kind = "mem_snapshot"`)

`MEMS` with every committed guest page, `META` with the frame number and time.
