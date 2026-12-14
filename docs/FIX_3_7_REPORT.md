# 3.7 PCI BAR post-restart block-overlap defect: fix report

## Approach taken: full fix (journal records BAR block indices + quarantine on restart)
- The journal entry `jnl_entry_t` gains `uint64_t blockmap` (bit i = BAR block i), growing the entry from 576 to 584
  bytes, and `JNL_VERSION` goes 1 -> 2. Matching changes in `journal.h`, `journal.c` (`jnl_put` writes blockmap, the crc
  covers the field), `tests/pbt/aimem_logic.py`, and the related property tests.
- Driver start-up: `pcibar_init` no longer zeroes; it first marks every BAR block `dev_used` (quarantined). After the
  journal is decoded, `pcibar_settle` handles them: blocks claimed by a live old entry's blockmap stay `dev_used` and are
  marked `dev_old` (not zeroed); every other block is zeroed and returned to the pool.
- When an old holder is cleared (its mapping disappears or it is terminated), `old_entry_clear` zeroes its quarantined
  blocks and frees them back to the pool; if another old entry still claims the same block, the block stays quarantined.
- An old-format (576-byte entry) journal file fails the size check: it is wiped and rebuilt and counted as one loss
  (conservative — it is not misread under the new layout).
- System-RAM / typed-memory backends: blockmap is always 0, and all the new code is guarded by `g.dev_n`, so behavior is
  unchanged.

## Why this approach
- Root cause: after restart, all `dev_used` flags are cleared and `pcibar_init` zeroes the old blocks, so a new
  allocation overlaps a block an old holder still maps and destroys its data.
- The full fix quarantines only the occupied blocks and keeps the rest of the capacity available; the change is confined
  to the PCI BAR path, and the risk is covered by the property tests, ASan, and the three-backend full regression.
- The alternative (refuse any new arena allocation on the PCI BAR backend while a live old entry exists, returning
  `EAGAIN` with an audit) is simpler but makes the whole backend unusable; it is kept as a fallback only if the full fix
  failed to verify.

## Known limitations
- If the journal is lost entirely, or both copies of an entry are corrupt, the block indices are unknown and the
  corresponding blocks are treated as free, so overlap is still possible.
- blockmap tops out at 64 blocks (= `AIMEM_MAX_ARENAS`).

## Status
Files changed: `src/devm_aimem.c`, `src/journal.c`, `src/journal.h`, `tests/pbt/aimem_logic.py`,
`tests/pbt/test_journal_both_corrupt.py`, plus the test scripts `tests/t28_pcibar_realloc.sh` (added verdict and release
checks) and `tests/t28_jdump.c` (dumps under the new entry layout). Synced to aimem-work and checked file by file with
sha256.

## Verification record
Everything below is on the post-fix build (`devm-aimem` cksum `1650700105 71936`, sha256 first 16 `62ba63b39a0b2d5b`).

| Item | Result | Evidence |
|---|---|---|
| Build `make all/probes/hardened/devm-aimem-fi/host-asan` | all RC=0, zero warnings (`-Werror`) | previous terminal output (not separately archived) |
| Property tests (normal build) | 38 passed | `docs/evidence/pbt_run.log` |
| Property tests (ASan+UBSan build of journal.c/recovery.c) | 38 passed, no sanitizer reports; the negative control reports as expected | `docs/evidence/asan_pbt_run.log` (the pre-fix record kept as `*_before_3_7_fix.log`) |
| T28 PCI BAR post-restart block overlap (run 75) | VERDICT=PASS: `ov_s1_phys=0` (4 in pre-fix runs 64/65), `s1_corrupt_lines=0` (1 pre-fix), `s1_saw_n1_data=0` (1 pre-fix), driver log `pci-bar: 8 blocks quarantined for surviving old holders, 56 zeroed and free`, S1's 4 blocks zeroed and returned to the pool after it exits | `T28_run75.log`, `T28_driver_G2_run75.log` |
| T28 with the UBSan driver (run 88) | VERDICT=PASS, same numbers; 0 UBSan reports | `T28_run88.log`, `san_driver_run85.log` |
| Three-backend full regression T00-T23 (runs 76/77/78: system RAM / `/below4G` / PCI BAR) | 23/23 each | `RESULTS_run76/77/78.md`, `full76/77/78.out` |
| T24 (runs 76/77/78) | system RAM, `/below4G`: W 64/2/2 audits/1 returned, A 64 succeed 66 fail; PCI BAR: W the same, A 48 succeed 82 `ENOMEM`, same as pre-fix run 63 | `T24_run76/77/78.log` |
| T25 (runs 76/77/78) | system RAM, `/below4G`: g1=64 g2=64, 2 audits, 1 returned; PCI BAR: g1=56 g2=0, 0 audits, 1 returned (pool full before slots, same as run 63). PCI BAR generation-2 driver log: `56 blocks quarantined for surviving old holders, 8 zeroed and free` | `T25_run76/77/78.log`, `T25_driver_G2_run78.log` |
| T27 mapping-table read-failure injection (runs 76/77/78) | all three backends a=1 b=1 d=1; after a PCI BAR background holder is terminated the audit reads `PCI BAR block 12..15 released after old holder ... cleared` | `T27_run76/77/78.log` |
| T26c in-guest reboot and driver kill -9 (runs 79/80/81: system RAM / `/below4G` / PCI BAR) | same on all three: after kill -9 the journal is kept (224400 bytes, cksum identical before/after), the restarted driver reads back 2 entries, the background holder is terminated and the safety holder kept; after a guest reboot the journal is gone, the old holders are gone, `journal: created new`; `shutdown -b` does not reset. PCI BAR block count after the grace period 20/48 -> 16/48 | `T26c_run79/80/81.log` |
| T26d PCI BAR whole-machine reboot (run 83 `shutdown`, run 84 monitor `system_reset` control) | see `docs/FAILURE_MODEL.md` 3.5 | `T26d_run83/84.log` |
| T29 old-format (`JNL_VERSION`=1) journal file | 2/2: the 221328-byte old file is rebuilt as 224400 bytes, `journal_lost=1(unacked)`, and a second restart does not re-increment | `T29_run82.log` |

Test-script issue (not a driver defect): runs 73/74 of T28 were judged FAIL because the "before S1 exits" block count
was sampled while N1/N2 had not yet exited (16 blocks), and `slay -9 -f t28_holder` then terminated them together, so the
released amount came out as 8 blocks. Run 75, with a `sleep 10` added before sampling, read 4 blocks and PASSed; the
other numbers are the same across the three runs.

## Old-journal compatibility behavior (measured)
The driver decides the format by file size alone (`src/devm_aimem.c` `journal_open`: `st.st_size != sizeof(jnl_file_t)`)
and does not read the old file's contents: an old-format file (221328 bytes) is truncated and rebuilt as the new format
(224400 bytes), the journal is set to `lost_count=1`, it prints
`journal: size 221328 != 224400 (format changed), reinitialised, lost_count=1` and writes an audit; `aimemctl status`
shows `journal_lost=1(unacked)` (measured). By the code (`g.lost_unacked` in `update_level` forces the level to
critical), the level should be critical until acknowledged, but T29 did not capture a `level` line, so that point is not
measured. Holders recorded in the old file are not read back: they are neither counted into `legacy_*` nor terminated,
and the PCI BAR blocks they occupy are treated as free (the same limitation as "journal lost entirely"). Basis:
`tests/t29_old_journal.sh` run 82 (an all-zero old-size file, and an old-size file written with magic `AIMJ` and
`version=1`, once each).
**Not tested:** an old file with valid entries written by a genuine older driver (a `JNL_VERSION`=1 build) at run time;
an upgrade where old holders are still alive. The property tests only cover the encode/decode in `journal.c`, not this
size-based decision in the driver code.
