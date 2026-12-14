# Failure model of devm-aimem

Measured on QNX SDP 8.0.0 x86_64 (QEMU/KVM). Logs: `tests/d8_run1.log`, `tests/d8_run3.log`,
`tests/d5_d6_runBC.log`, `tests/d7_d9_run1.log`. The restart-recovery parts of sections 3 and 4 are in
`docs/evidence/T22_run51.log` through `T22_run53.log`, `T23_run51.log` through `T23_run53.log`, and
`docs/evidence/backends_restart/` (run 54 typed memory, run 55 PCI BAR).

## 1. A client dies (`kill -9`, crash)
- QNX closes the client's connection; `io_close_ocb` returns every block and every model workspace charge.
- Measured: background usage 16 MiB -> 0 within 100 ms of `kill -9`.
- Blocks are destroyed, never recycled, so no data reaches another client.

## 2. A background client ignores a pressure notification
- The driver force-revokes the requested tail blocks when `grace_ms` expires (`shm_revoke`).
- The client gets `SIGSEGV` on its next access to those pages; its other blocks stay valid.
- The waiting safety request is answered after exactly `grace_ms` (measured 50 ms with grace 50 ms).

## 3. The driver itself dies (`kill -9`)

### 3.1 While it is down (measured)

| Item | Result |
|---|---|
| Client's mapped weights | still readable, checksum unchanged |
| Client's mapped arena blocks | still readable and writable |
| Client's next driver call | `EBADF`, so the loss is detected reliably (`aimem_ping`) |
| `/dev/aimem` | absent until the driver is restarted |
| Journal object `/dev/shmem/aimem_journal` | still present after the driver exits (both T22 and T23 restarts read it back); mode `-rw-------`, owner root |

Why: the memory belongs to kernel shared-memory objects that live as long as anything maps them. A driver crash does
not interrupt inference that is already running.

Lost while it is down:
- No governance: nothing can be revoked and nothing new can be allocated.
- Until the restarted driver reads the journal (i.e. before it comes up), real usage can exceed the accounts.
- **Only the creator can reclaim.** After the creator exits, `shm_revoke()` on that object returns `EPERM`, even from a
  caller holding an fd to it (measured: handing the object to a "custodian process", and to a restarted driver, both
  fail; `tests/probe_keeper.c`, `tests/x4_probe_keeper_run1.log`). So after a driver crash, memory an old client still
  maps cannot be reclaimed directly by any process until that client unmaps it or exits. The way around it is to make a
  small, long-lived custodian process the creator of every object and keep the policy in a separate, restartable
  process. That design was evaluated and not implemented (optional item X4).
- A client mapping even a single subrange of the old weight vault pins the **whole** old vault object (measured: about
  64 MiB stays held until the client unmaps it).

### 3.2 Recovery after a restart (measured, T22, T23)

Because `shm_revoke` is impossible, recovery relies on "a journal + terminating the holding process":

- **Journal.** Each time the driver records a holding for a process (an arena block's byte count and each block's
  `dev,ino`, or a weight mapping authorization) it writes it into `/dev/shmem/aimem_journal`. The file has two copies,
  each entry and header carrying an FNV-1a checksum; every entry is written to copy A first, then copy B. The driver
  opens the file before dropping any abilities and refuses to start if it cannot. Several connections of one process
  share a weight slot (see the CODELAB pitfall).
- **Read back.** On restart each entry picks the copy whose checksum is valid (if both are valid, the one with the
  larger sequence number). An entry's bytes are charged to the accounts first: `legacy_bg`, `legacy_safety`; admission
  and free space are both computed as "pool capacity minus old usage", so while an old holder is still present a new
  request cannot over-allocate the pool.
- **Decide.** For each old holder, do not trust the client, read only the kernel: `DCMD_PROC_INFO` on `/proc/<pid>/as`
  (process start time, to guard against pid reuse) and `DCMD_PROC_MAPINFO` (the `dev,ino` in the mapping table). Three
  outcomes: identity mismatch or process gone -> clear the entry, **send no signal**; identity matches but the mapping
  table no longer has the old object -> clear; identity matches and the old object is still mapped -> by tier. A
  mapping-table read failure is treated as "still holding" (the behavior of `recovery_decide`/`recovery_holds` in code;
  no read failure was constructed on target): a background holder then reaches the terminate step after the grace
  period, a safety holder is still only accounted. A matched object that belongs to the new driver's own set of created
  objects (Own_Object) does not count as an old object (after an object is destroyed its `ino` can be reused by a new
  object, see CODELAB).
- **Background tier.** After restart wait `[recovery] grace_ms` (default 2000 ms, range 100..60000, out of range refuses
  to start); still holding at expiry means `SIGKILL`: re-verify identity before signalling, poll `/proc/<pid>` after
  signalling until it disappears (up to 1000 ms) before clearing the entry; on timeout or a failed `kill`, keep the
  entry and try again next pass.
- **Safety tier.** Never terminated, only counted into `legacy_safety`, rechecked about once a second (5 records in T22,
  adjacent interval 1000-1003 ms); the entry is cleared and the usage returns to 0 once the holder exits on its own.
- **Audit.** Every decision writes one slog2 `RECOVERY:` record (pid, tier, byte count, identity result, mapping result,
  decision `WAIT/KEEP/CLEAR/KILL`).

T22 measured numbers (run 51; the other four runs have the same structure):

| Holder | +1 s after restart | after the grace period | result |
|---|---|---|---|
| A background, stubborn, 16 MiB | counted into `legacy_bg` | `KILL`, `sigkill-confirmed-gone` | `killed`=1, process gone |
| B safety, stubborn, 16 MiB | `legacy_safety`=16777216 | `KEEP`, keeps rechecking | not terminated; `legacy_safety` back to 0 after it exits |
| C `d8_client`, background, 8 MiB, cooperating | counted into `legacy_bg` | `CLEAR` (no longer maps the old object after reconnect) | not terminated, log has `reconnected`, `new arena: OK` |
| E background, exited while the driver was down | `CLEAR`, `identity=absent` | - | never signalled; `killed`=0 at restart +1 s |

At restart +1 s: `legacy_bg`=25165824 (A 16 MiB + C 8 MiB), `legacy_safety`=16777216, `holders`=3, `cleared`=1,
`killed`=0. After the grace period: `legacy_bg`=0, `killed`=1. T22 passed on all of runs 51-55 (three backends).

T23 measured (`journal_poke` corrupts the journal while the driver is down; each mode starts from a clean state):

| Corruption | Accounting after restart | Admin operation |
|---|---|---|
| Only copy A of an entry | Same as uncorrupted: `legacy_safety`=16777216, `unattributed`=0, the holder is still alive | - |
| Both copies of one entry | The entry is unreadable, `unattributed`=16777216 (equal to the byte count `journal_poke` reported), `legacy_safety`=0; no process terminated | uid 1001 running `clear-unattributed` gets `EACCES`, numbers unchanged; after root runs it, back to 0 |
| Both headers | `journal_lost` +1, old usage counts as 0, pressure level pinned to `critical`, the `recovery` line carries `(unacked)` | uid 1001 running `ack` gets `EACCES`, still `critical`; after root runs `aimemctl recovery ack` the level returns to `normal`, `journal_lost` stays 1 |

### 3.3 Limits that still hold
- Terminating a background holder is not "reclaim": it loses all its working state. This is the choice given "no
  `shm_revoke`", not a performance optimization.
- A safety holder's old usage occupies the pool until it exits, so the amount available to new requests drops
  accordingly (T22: 16 MiB).
- Accounting accuracy depends on the journal. An entry corrupt in both copies can only be recorded as `unattributed`;
  the driver does not know who holds it, terminates no process, and requires a manual (root) acknowledgement to clear.
  With both headers corrupt, old usage counts as 0, real usage may be more, so the level is pinned to `critical` until
  acknowledged.
- Journal-slot exhaustion (measured, T24, T25, see 3.4).
- Journal and old holders across an in-guest reboot (measured, T26c, see 3.5).
- Mapping-table read failure (measured, T27, see 3.5): the background holder is terminated, the safety holder is kept.
- On the PCI BAR backend a restarted driver's new blocks overlap an old holder's blocks (a defect measured in T28,
  **fixed**, regression passed runs 75/88, see 3.7). Remaining limit after the fix: when the journal is lost entirely,
  both copies of an entry are corrupt, or the journal is an old format, the blocks an old holder occupies are unknown
  and treated as free, so overlap is still possible.
- **Still not measured:** mapping-table read failure under a real kernel; arena journal-slot exhaustion on the PCI BAR
  backend (pool capacity limits before slots); running the driver itself under ASan (the QNX 8.0 SDK's ASan runtime
  SIGSEGVs itself when a resource manager gets its first message, see 3.8; UBSan has run the key tests); the upgrade
  path for an old journal with entries written by a genuine older driver (see 3.7).

### 3.4 Journal-slot exhaustion (measured, T24, T25)

Slots: 64 weight slots (shared per process, several connections of one process share one) and 128 arena slots (one per
arena). Old-generation entries also occupy slots until they are cleared. With no free slot the driver refuses the
request **before creating any block**, returns `EAGAIN`, and writes a slog2 audit (`JOURNAL: no free weights slot` or
`JOURNAL: no free arena slot`), so every holding has a journal record.

| Item | Measured |
|---|---|
| Weight slots (T24) | 66 different processes map weights at once: 64 succeed, 2 get `EAGAIN`, exactly 2 audits; after a holder exits, a new mapping succeeds |
| Same-generation arenas (T24) | trying to open 130 background arenas: 64 succeed, 66 get `ENOSPC`, **no** JOURNAL audit. The reason is the driver's arena table cap `AIMEM_MAX_ARENAS`=64, so 128 arena slots cannot fill within one generation |
| Arena slots filled by accumulation across generations (T25) | three driver generations: 64 safety holders each, with a `kill -9` of the driver at the start of the last two. Generation 3 reads back 128 old entries (`legacy_safety`=268435456, `holders`=128). A new arena in either tier gets `EAGAIN`, exactly 2 audits; weight mapping still succeeds (weight slots are separate). After terminating one old holder `cleared`=1, `holders`=127, a new arena succeeds |

The other two backends (after the saturation fix, evidence `T24_run62/63.log`, `T25_run62/63.log`):

| Backend | T24 weights | T24 same-generation arenas | T25 cross-generation |
|---|---|---|---|
| Typed memory `/below4G` (run 62) | 64 succeed, 2 `EAGAIN`, 2 audits, success after return | 64 succeed, 66 `ENOSPC`, no JOURNAL audit | generation 3 reads back 128 entries (`legacy_safety`=268435456), a new arena gets `EAGAIN`, 2 audits, success after terminating one old holder |
| PCI BAR `ivshmem` (run 63) | same (64 / 2 / 2 audits) | 48 succeed, 82 `ENOMEM`, no JOURNAL audit | **slot exhaustion is never reached**: generation 1 builds 56, restart reads back 56 entries (`legacy_safety`=117440512), pool `free=0 MiB`, generations 2 and 3 get `ENOMEM` on every new arena, no `no free arena slot` audit; success after terminating one old holder |

On the PCI BAR backend the total number of arenas is bounded by the blocks in the BAR (64 in this config, cap
`AIMEM_MAX_ARENAS`=64), which is below the 128 arena slots, so journal slots never run out before pool capacity on this
backend; old-holder usage is still counted, and when the pool is full new requests are refused (`ENOMEM`), with no
"usage without a record".

Meaning: safety-tier old holders can fill the slots only if the driver crashes several times in a row and the old
holders never exit. New requests are then refused, with no "usage without a record". Recovery needs the old holders to
exit, or a manual termination of them.

### 3.5 Journal across a whole-machine reboot (T26, T26c, measured)

The journal object `/dev/shmem/aimem_journal` is an in-memory shared-memory object, **expected** to disappear across a
system reboot.

**Root cause of the earlier "ssh times out after reboot" (found):** a wrong command. `use shutdown` shows
`-b  Shut down but do not reboot (equivalent to "-S system")`, i.e. `shutdown -b` shuts down without rebooting; the
default (no `-b`) reboots. The VM started by `scripts/qnx_vm_start.sh` has a QEMU monitor socket and a `cpu_reset` log;
`T26c_run61.log` stage C records: 20 s after `shutdown -b` the host-side ssh is still `Connection timed out during
banner exchange`, the QEMU reset count is unchanged (40 -> 40), and monitor `info status` is `running`; after a monitor
`system_reset` the guest boots normally, the reset count goes up by 8 (the count is the number of `CPU Reset` lines in
the log; one whole-machine reset adds 8 lines, the exact breakdown not examined further), and ssh recovers within
seconds. A plain `shutdown` (no `-b`): reset count 32 -> 40, ssh recovers. Ruled out: the QEMU command line has no
`-no-reboot` and is not snapshot mode (`-drive` has no `snapshot=on`, `/data` writes survive a reboot); port forwarding
`hostfwd=tcp:127.0.0.1:2222-10.0.2.15:22` is correct; the `qnxssh` helper already uses
`UserKnownHostsFile=/dev/null`, no ControlMaster, so it is unaffected by stale connections or known_hosts; after reset
the console shows Networking and sshd restarted by the boot script (`ifconfig` sets the static address 10.0.2.15),
not relying on a first-boot script. The old doc's "the guest reboots to Startup complete within seconds after
`shutdown -b`" was a misread of the first-boot console output, now corrected.

**In-guest reboot (`shutdown`, runs 61, 62, 63, once per backend):** with the driver running and both a background and
a safety holder present, a plain reboot: afterwards `/dev/shmem` has only `pci` and `slogger2`, no `aimem_journal`; the
old holder processes are gone; the `/data` marker files remain; the driver reports `journal: created new`, `holders`=0,
`legacy_*`=0, accounts 0. Same on all three backends. **A `kill -9` of the driver alone (no guest reboot):** the journal
file is kept (221328 bytes, the old pre-fix format; 224400 bytes after the fix, `cksum` identical before/after), and the
restarted driver reads back 2 entries (`legacy_bg`=8 MiB, `legacy_safety`=16 MiB), the background holder is terminated
after the grace period (`killed`=1), the safety holder is kept. Same on all three backends.

Earlier measurements:

- Cold restart (stop the QEMU process, then start with `scripts/run_qemu_ivshmem.sh start`): `/dev/shmem` has no
  `aimem_journal`, and the two holder processes left before the restart do not exist either; the driver reports
  `journal: created new`, `holders`=0, accounts 0. The files on `/data` (including a marker file written before the
  restart) remain. This is a new VM process, so objects disappearing is expected — it says nothing about in-guest reboot
  behavior.
- `shutdown -b` (`T26_run59`, `T26_run60`, mistaken for a reboot at the time): the journal existed before (221328 bytes,
  header `total_bytes` of 8 MiB and 16 MiB, i.e. records for two holders). After the command the guest did not reset and
  ssh kept timing out (`Connection timed out during banner exchange`, waited about 7 min then 150 s), so `/dev/shmem`
  could not be checked. Reason above: `-b` is shut down without reboot. These two were **not** reboot measurements; the
  reboot result stands as the T26c above.
- In `T26_run59.log` the two holders failed to start because the script did not wait for the driver to be ready
  (`aimem_open: No such file or directory`), so that run's pre-restart journal content came from an earlier test;
  `T26_run60.log` fixed the script and both holders started successfully.

**Recheck after the 3.7 fix (runs 79/80/81, `T26c_run79/80/81.log`, system RAM / `/below4G` / PCI BAR):** same as runs
61-63; the journal file size becomes 224400 bytes (the new entry layout). On the PCI BAR backend after a kill -9 restart
the driver holds 20/48 blocks, and after the grace period the background old holder is terminated and its 4 blocks
freed, dropping to 16/48.

**PCI BAR whole-machine reboot (T26d, `tests/t26d_pcibar_reboot.sh`, config `aimem_pcibar.conf`):** with the driver
running and a background 8 MiB and a safety 16 MiB holder (both writing `0x5A`) present, reboot the guest; `ivshmem`
contents are counted host-side by reading `/dev/shm/aimem_ivshmem` (`tests/bar_scan.py`, 128 MiB, by 4 KiB page).

| Stage | Run 83: `scripts/qnx_vm_reboot.sh` (`shutdown`, no `-b`) | Run 84 control: QEMU monitor `system_reset` |
|---|---|---|
| Before reboot | 20/48 blocks, 14336 non-zero pages (all `0x5A`) | same |
| Reset count | 160 -> 168, ssh recovers in ~7 s | 168 -> 176 |
| After reboot, before driver start | `/dev/shmem` has only `pci`, `slogger2`, no journal; the old holders and the driver are gone; non-zero pages **8192** | same, but non-zero pages **14336** (contents fully preserved) |
| After driver start | `journal: created new`; `pci-bar: 0 blocks quarantined for surviving old holders, 48 zeroed and free`; `holders=0`, accounts 0; non-zero pages 8192 | same; non-zero pages 14336 -> **8192** |
| New driver usable | a new background 8 MiB arena succeeds | same |

Explanation: a guest reset by itself does not clear `ivshmem` (run 84's contents are fully preserved after reset). The
6144 pages (24 MiB) missing in run 83 are exactly the two holders' arenas: the normal shutdown ended the holders and
the driver zeroed those blocks on release. After driver start both runs leave 8192 non-zero pages (32 MiB, all `0x5A`).
**[speculation/to be verified]** this is the last 32 MiB of the BAR that this config does not use (`aimem_pcibar.conf`
uses only 48 blocks = 96 MiB, the BAR is 128 MiB), written by an earlier test that used the 64-block config
(`aimem_slots_pcibar.conf`); the driver does not zero regions outside its pool, and this run did not distinguish by
address. The journal disappears on reboot, so the new driver has no old entries to quarantine and zeroes all 48 blocks
back into the pool; the old holder processes disappear at the same time, so there is no overlapping object.

Effect on the recovery logic: if the journal disappears on reboot, the old holder processes disappear too, so accounts
of 0 are correct and the driver starts with a new journal. If the journal object is preserved but the processes are
gone, the entries are cleared as `identity=absent` (T22's E holder). In neither case is a process killed by mistake.

**Mapping-table read failure (T27, measured on target).** In the driver, a read failure comes from
`devctl(DCMD_PROC_MAPINFO)` returning an error, a returned count exceeding the buffer, or out of memory
(`facts_collect`); it then records `RM_ERROR` and writes `RECOVERY: pid=... map table read failed, treated as holding`,
handling it as "still holding". A real kernel read failure cannot be constructed, so fault injection is used:
`make devm-aimem-fi` builds with `-DAIMEM_FAULT_INJECT` (output `build/x86_64/devm-aimem-fi`), a small `#ifdef`-guarded
piece in `facts_collect` that, when the environment variable `AIMEM_TEST_MAPFAIL=<pid>` matches, makes that pid's first
`DCMD_PROC_MAPINFO` return `EIO`. Run 68 (`T27_run68.log`, `tests/t27_mapfail.sh`); each stage has generation 1 build a
holder, `kill -9`, then start generation 2 with the variable:

| Stage | Measured |
|---|---|
| A background holder read failure | within the grace period `decision=WAIT ... maps=error`, after it `decision=KILL ... maps=error note=sigkill-confirmed-gone`, the process terminated; the same-generation safety holder (not injected) `KEEP maps=holds`, alive |
| B safety holder read failure | `decision=KEEP ... maps=error` 6 times (first plus 5 rechecks), no `KILL` for that pid, the process still alive after the grace period, each read failure writing `map table read failed, treated as holding`; the same-generation background holder (not injected) terminated, `maps=holds` |
| D control: default build with the same variable | the variable is ignored: no `FAULT-INJECT` in the driver log, audit `maps=holds`, the background holder terminated on the normal path |

The default build has no injection code: the `devm-aimem` sha256 is the same as the build before the injection code was
added (`968a5da2fc067cabaf6fb3d0093c7e1e72e37cd02695421568dbca5074f33f0c`), the string table has no
`AIMEM_TEST_MAPFAIL`/`FAULT-INJECT`, the disassembled instruction sequence matches the pre-injection one
(`docs/evidence/build_compare_run64.log`); the default build passed the full regression at run 69, 23/23. Run 67 was the
first attempt and its B stage was judged FAIL, both reasons on the test-script side: the injection hint line was
truncated by stdout flushing, so the string match in the verdict missed; and the script used `slay -f devm-aimem` to end
the driver, which did not match the injection driver's process name `devm-aimem-fi`, leaving 5 old-generation drivers
behind. Both were fixed (a single `write` for the hint, `kill_drv` ending both names and requiring 0 leftovers), and run
68's three stages all passed. Run 67's evidence is kept, not used as a conclusion.
**This verifies the driver's reaction after the read fails; what makes a real kernel fail that read has not been
constructed.**

### 3.6 `proc_start_time` and `drop_abilities`

The driver accepts connections only after `drop_abilities` (giving up spawn, fork, mem_phys, io, interrupt, pathspace,
setuid, and so on), and at every connection open it reads the client's `/proc/<pid>/as` (`DCMD_PROC_INFO`) for the start
time, refusing the connection if it cannot read it. Code order (`src/devm_aimem.c`): the `dispatch_block` loop is
entered only after `drop_abilities()` and the self-test, so every read at connection open happens after abilities are
dropped. Measured: reading another process's `/proc/<pid>/as` (clients of uid 1001, 1002; the driver is root) works
after abilities are dropped. Evidence: all client connections in runs 51-56 succeeded, with no `OPEN: cannot read start
time` audit in `docs/evidence`; in T22 the recovery thread's per-second recheck (`recheck#1` to `recheck#5`, after the
driver has been up 1 s, i.e. after abilities are dropped) reads the old holders' start time and mapping table and gets
`identity=match`, `maps=hold`, and `identity=absent` once a holder exits (`T22_run56.log`). No refusal was observed, and
the "before abilities are dropped" behavior was not compared.

### 3.7 PCI BAR backend: new blocks overlap an old holder after a driver `kill -9` restart (a defect measured in T28, fixed)

**Status: fixed (full approach: journal records BAR block indices + quarantine on restart); the detailed record is in
`docs/FIX_3_7_REPORT.md`.** The fix and regression results come first, then the pre-fix analysis is kept verbatim.

**The fix:** `jnl_entry_t` gains `uint64_t blockmap` (bit i = BAR block i), the entry grows 576 -> 584 bytes,
`JNL_VERSION` goes 1 -> 2, the journal file 221328 -> 224400 bytes. `pcibar_init` no longer zeroes; at start-up it first
marks every BAR block as used, and after the journal is decoded `pcibar_settle` marks the blocks claimed by a live old
entry as quarantined (`dev_old`, not zeroed, not allocated) and zeroes the rest back into the pool; when an old holder
is cleared (its mapping disappears or it is terminated) `old_entry_clear` zeroes and frees its blocks, keeping a block
quarantined if another live old entry also claims it. On the system-RAM and typed-memory backends `blockmap` is always 0
and behavior is unchanged.

**Regression results:**

| Item | Pre-fix (runs 64/65) | Post-fix (run 75; run 88 with the UBSan driver is the same) |
|---|---|---|
| Blocks of N1 overlapping the live S1's physical addresses `ov_s1_phys` | 4 | 0 |
| S1 data-corruption events `s1_corrupt_lines` | 1 | 0 |
| S1 reading N1's data `s1_saw_n1_data` | 1 (run 65) | 0 |
| Generation-2 driver start | all blocks zeroed | `pci-bar: 8 blocks quarantined for surviving old holders, 56 zeroed and free` |
| After S1 exits | — | its 4 blocks zeroed and returned to the pool (usage 12 -> 8 blocks), with a `PCI BAR block N released after old holder ... cleared` audit |

Three-backend full regression (runs 76/77/78) T00-T23 23/23 each; T24, T25 the same numbers as pre-fix; T27 all three
backends a=1 b=1 d=1; T26c (runs 79-81) the same as pre-fix on all three; property tests (normal and ASan+UBSan builds)
pass. The T28 FAILs in runs 73/74 were a script sampling-timing issue (see `FIX_3_7_REPORT.md`), not a driver defect.

**Old-journal (`JNL_VERSION`=1) compatibility (measured, T29 run 82):** the driver decides by file size, the 221328-byte
old file is rebuilt as the new format, `journal_lost=1(unacked)`, and a second restart does not re-increment. Entries in
the old file are not read back, their holders are not counted or terminated, and the PCI BAR blocks they occupy are
treated as free. **Not tested:** an old file with valid entries written by a genuine older driver, and an upgrade where
old holders are still alive.

**Limits that remain after the fix:** in the three cases of journal lost entirely, both copies of an entry corrupt, and
an old-format journal, the block indices are unknown and overlap is still possible; `blockmap` tops out at 64 blocks
(= `AIMEM_MAX_ARENAS`).

---

The pre-fix analysis (runs 64/65), kept verbatim:

**The constructed situation:** the accounts have headroom, but blocks are still held by an old holder, and the new
driver's `dev_used` has all been cleared. `tests/t28_pcibar_realloc.sh`, config `aimem_slots_pcibar.conf` (`ivshmem`
BAR2, 128 MiB, 2 MiB blocks, 64 blocks): generation 1 first builds a safety holder S1 (8 MiB) then a background holder
B1 (8 MiB); `kill -9` the driver; generation 2 starts; then build a new safety holder N1 and a new background holder N2
(8 MiB each). The holder `tests/t28_holder.c` gets each block's physical address with `mem_offset64`, gets its mapped
objects' `dev:ino` from `/proc/self/as` `DCMD_PROC_MAPINFO`, and checks its own written contents every second.
`tests/t28_jdump.c` dumps the journal entries read-only. Evidence: `T28_run64.log`, `T28_run65.log` (run 65 adds
`mapinfo_offset` and a "content-source change" print).

**Result (run 65, run 64 the same):**

| Item | Measured |
|---|---|
| Before restart | `16/64 blocks in use` (the first 8 are the safety model's reserved workspace, S1 holds blocks 8-11, B1 holds blocks 12-15); two journal entries, recording S1's and B1's `dev:ino` |
| Right after restart | `8/64 blocks in use` (only the reserved workspace); `pool free=104 MiB`, `recovery legacy_safety=8388608`; only S1's journal entry remains (B1 was terminated within the grace period, `killed=1`) |
| Blocks N1 (safety) got | physical addresses `0xf1000000 0xf1200000 0xf1400000 0xf1600000`, **exactly the same as the still-live S1's blocks**; different `dev:ino` (the new driver rebuilt the objects), so S1's old `dev:ino` and N1's new `dev:ino` do not intersect, and "deciding by `dev:ino`" cannot see the overlap |
| Blocks N2 (background) got | 4 blocks from `0xf1800000`, the same as B1's; B1 was already terminated, so no live holder is affected |
| S1's data | the first check after restart (t=8 s) is all 0 (the new driver zeroes all BAR blocks at start); after N1 is built, S1 reads N1's content (`got=0x4e00…`); after N1 exits and the blocks are zeroed, it goes back to 0 |
| N1's data | intact throughout (it is the later writer) |

**Why there was no protection (code locations, `src/devm_aimem.c`):**
- `block_create` (l.612-): the PCI BAR path takes the first block whose `dev_used[i]` is false by index (l.617-618).
- `pcibar_init` (l.2104-): at every start it rebuilds a new object for each BAR block (`shm_open` + `SHMCTL_PHYS`),
  `memset(p, 0, …)` zeroes it (l.2135), `dev_used[i] = false` (l.2139). The kernel allows building another object over
  the same physical range, and allows that object to be mapped at the same time by an old object another process still
  maps, with no error.
- Restart recovery accounts only by bytes (`legacy_safety`, `legacy_bg`) and uses the old `dev:ino` to decide whether an
  old holder still maps the old object; it does not know which blocks an old holder occupies and does not exclude them
  from `dev_used`. The accounts stop "total over capacity" but not "the same block handed to two parties": in this test
  the pool still had 104 MiB free, so letting the allocation through was correct — the block choice was wrong.
- Because `procfs_mapinfo.offset` measured as 0 (`mapinfo_offset=0x0`), the driver cannot read the physical blocks an
  old holder occupies directly from its mapping table. **[speculation/to be verified]** whether `DCMD_PROC_PAGEDATA`
  can give the physical address was not tried.

**Impact:** only the PCI BAR backend. The system-RAM and typed-memory backends use freshly created anonymous objects, so
old blocks are not handed out again after a restart. On the PCI BAR backend, as long as a live old holder remains after
a driver restart (safety holders are not terminated), a new holder (any tier) gets the same physical block by index:
they can read each other's data and overwrite each other. The new driver's zeroing at start also wipes a live safety
holder's data directly. T17 (run 63, PCI BAR backend passed) only checks that old mappings are still readable/writable
and that a client can reconnect and build a new arena after the restart; it does not check whether old and new blocks
overlap, so its pass does not contradict this defect.

**Suggested fix (not implemented, needs your decision):**
1. Have the journal record BAR block indices (add a field to `jnl_entry_t` and raise the journal version; `jnl_obj_t` is
   currently pinned to 16 bytes by `_Static_assert`). On restart, for each still-live old entry, set the matching
   `dev_used` to true (quarantine), and zero and free it only after the old holder is cleared or terminated.
2. `pcibar_init` no longer unconditionally zeroes every block: read the journal first, skip the blocks occupied by old
   entries, and zero them on release instead.
3. A conservative alternative without a journal field: on the PCI BAR backend, as long as a live old arena entry exists
   in the journal at start, refuse all new arena allocations (`EAGAIN`) until every old holder is cleared. Safe, but it
   makes a new safety request wait until the old safety holder exits.
After fixing, regress with `tests/t28_pcibar_realloc.sh`: N1/N2's physical addresses must not intersect the live S1's,
and S1's data must not change.

### 3.8 Hardened build and sanitizer (runs 64-69; the driver itself runs 85-88)

- `make hardened`: `-fstack-protector-strong -D_FORTIFY_SOURCE=2 -Wformat=2 -Wformat-security -Warray-bounds`, qcc zero
  warnings. In run 66, swapped into `/data/devm-aimem`, T00-T23 23/23, T24, T25, T26c pass; the default build was
  swapped back after the run (cksum compared). The default build already has `__stack_chk_*` references (the same 59),
  so the visible change the hardened build adds is `__printf_chk`, `__fprintf_chk`, `__snprintf_chk`.
- `-fsanitize=address/undefined`: compiles; linking needs an explicit `-lasan`/`-lubsan`. On target the UBSan probe
  runs; the ASan probe exits after `This sanitizer needs at least 3G of RAM` (the VM has 2047 MB).
- **The driver itself (runs 85-88, `docs/evidence/san_driver_run85.log`):** `scripts/qnx_vm_start.sh` gained `QNX_VM_MEM`
  (default 2048 unchanged), and the VM was started at 4096 MiB.
  - `make devm-aimem-san` (`-fsanitize=address,undefined -lasan -lubsan`) builds, zero warnings. On target it must be
    started with `on -ad` to disable ASLR; the driver initializes and prints ready, but on the first `/dev/aimem` access
    ASan reports `DEADLYSIGNAL` / `nested bug in the same thread` and the process exits. The dumper's core, located with
    the SDK gdb and addr2line: the main thread SIGSEGVs in `__asan::Allocator::QuarantineChunk` ->
    `__asan::GetCurrentThread()` (`asan_thread.cpp:441`). A minimal resource manager with none of our code also crashes
    under ASan (all 3 modes, and with the quarantine disabled too), and UBSan-only is fine.
    **Conclusion: blocked on the QNX 8.0 SDK's ASan runtime vs. resource-manager message handling, not a driver defect;
    the driver ran no tests under ASan.**
  - `make devm-aimem-ubsan` (only `-fsanitize=undefined -lubsan`, 2033 check call sites): swapped into
    `/data/devm-aimem` temporarily, T00-T23 PCI BAR 23/23 (run 86), system RAM 23/23 (run 87), T28 PASS (run 88), with 0
    `runtime error` lines in all logs; the original driver was swapped back after the run (cksum identical before/after).
    The driver has no deliberate internal trip as a negative control; the basis that the UBSan runtime can report on
    target is the run-69 probe.

## 4. Restart and recovery

- Models are declared in the configuration (`[model NAME]` sections). The driver loads them **before** `/dev/aimem`
  appears, so a client never connects to a driver without its models. Before this change a client reconnected about
  0.5 s before the models were registered and got `ENOENT` (`tests/d8_run1.log` vs `tests/d8_run3.log`).
- `libaimem`: `aimem_reconnect()` reopens the session and marks old arenas as orphaned (still usable, no longer governed
  or growable). The application then maps the weights again, unmaps the old copy, and destroys the orphaned arenas once
  its data has moved.
- Measured with this sequence: reconnect + remap succeeded on the first try with the same checksum; free memory returned
  to the starting value (1767 -> 1768 MiB).
- **Recovery after a restart (see 3.2) and the client reconnecting are two separate things.** After the driver starts,
  the old holders in the journal are handled by tier: a background holder either releases the old object within the
  grace period (e.g. after `d8_client` reconnects, remaps, and builds a new arena, its old mapping is released and the
  entry is `CLEAR`ed) or is terminated after the grace period; a safety holder is not terminated. What the application
  must do is unchanged: on `aimem_ping()` returning `EBADF`, call `aimem_reconnect()` and move off the old arena quickly,
  so it is not terminated by the driver after the grace period.
- Measured T17: after the driver is `kill -9`ed, `d8_client`'s old weights and old arena are still readable/writable,
  and it reconnects and remaps successfully after the restart (passed on all of runs 51-55). T22's C (`d8_client`,
  cooperating) was not terminated during recovery, with `reconnected` and `new arena: OK` in the log.
- Restarting the driver automatically is the job of a system supervisor (e.g. SLM). An SLM configuration example is an
  optional task (X-list).

## 5. Bad configuration
- Unknown key, bad value, missing model file, or reservations larger than the pool: the driver
  refuses to start (fail closed) instead of running with defaults.
- Missing configuration file: built-in defaults that allow only root.

## 6. Privileges
- After start-up the driver denies and locks spawn, fork, mem_phys, io, interrupt, pathspace, setuid.
- A self-test then calls `posix_spawn`, a physical-memory `mmap`, and `ThreadCtl(IO_LEVEL)`;
  all must fail with `EPERM`, otherwise the driver exits.

## 7. Known limits
- One dispatch thread plus one background thread; requests are serialised by one mutex.
- The weight vault is allocated in full at start-up (`vault_mb`), even if models use less.
- `grace_ms` bounds the wait of a safety request beyond its reservation, not the allocation time
  of new blocks for such a burst (measured 50-110 ms for 16-48 MiB in this VM).

## 8. A client hoards handles or mappings
QNX counts every shared-memory handle that was created and not yet consumed against the creator's
`RLIMIT_SHM_HANDLES_NP` (QNX 8.0 C Library Reference, `shm_create_handle()`: `EAGAIN`; default 50). A client that
asks and never maps could once use up the driver's slots and starve everybody, the safety tier included.
- **Weights** no longer use handles. The client looks the model up (`DCMD_AIMEM_MAP_WEIGHTS`, which only marks the
  connection as authorised) and calls `mmap()` on `/dev/aimem`; `io_mmap()` answers with the vault object and the
  model's subrange (enhanced `_IO_MMAP` reply, "Handling mmap() messages" in Writing a Resource Manager). Each mapping is
  checked: same process as the connection (`msg->i.info.pid`), model looked up on this connection, read-only, within the
  model. T21: 4000 lookups never mapped, none refused; one connection remapped 200 times.
- **Arena blocks** keep single-use handles. Every block handle is charged to the client's memory budget, so unused
  handles are bounded by memory, and when a block is taken back `shm_revoke()` destroys its unused handle and returns the
  slot (official: "Any unused handles given to the recipient for that object are destroyed"; measured: closing alone
  does not, `tests/p3_handle_revoke_probe.log`). T21: one live connection left 4800 unused block handles behind, above
  the driver's limit of 4096, without a single refusal.
- **Why not blocks via `mmap()` as well:** the mapping is built after the driver's reply. A `shm_revoke()` between the two
  misses it: 4882 of 5000 mappings survived an immediate revoke (`tests/p3_mmap_ext_race.log`). A client could keep
  memory the driver has already counted as free, or (PCI BAR backend) see the next client's data. Weights are never
  revoked, so the race does not apply to them.
