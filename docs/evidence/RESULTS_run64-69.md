# Evidence index for rounds 64-69

Target: QNX SDP 8.0.0 x86_64 (local QEMU/KVM, 2047 MB RAM). The system-RAM backend uses `/data/aimem.conf` and `/data/aimem_slots.conf`,
the PCI BAR backend (T28 only) uses `/data/aimem_slots_pcibar.conf` (`1af4:1110` BAR2, 128 MiB, 2 MiB blocks).

| Round | Content | Driver binary | Result | Evidence |
|---|---|---|---|---|
| 64 | Builds (default / hardened / injection / sanitizer probe); first T28 run | default | T28: found PCI BAR block overlap after restart | `build_hardening_run64.log`, `build_compare_run64.log` (final version, including the injection build after the `fi_say` change), `T28_run64.log` |
| 65 | T28 rerun (the holder now prints `mapinfo_offset` and content-source changes) | default | 4 blocks overlap; S1 reads N1's data | `T28_run65.log`, `t28_summary_run65.out` |
| 66 | Hardened full run: T00-T23, T24, T25; T26c | `devm-aimem-hardened` (sha256 `5f0e0859…670b`), swapped into `/data/devm-aimem` and swapped back when done | T00-T23 23/23; T24 `W 64/2/2 A 64/66/0`; T25 `64/64/audit 2/reuse 1`; T26c done | `RESULTS_run66.md`, `full_run66.out`, `T24_summary_run66.out`, `T25_summary_run66.out`, `T26c_run66.log` |
| 67 | First T27 run (void) | `devm-aimem-fi` | a=1 b=0 d=1: phase B failed, the cause was in the test script (the notice line was truncated; `slay` did not kill the injection driver, 5 left over) | `T27_run67.log` |
| 68 | T27 after the fix | `devm-aimem-fi`, the control phase uses the default `devm-aimem` | a=1 b=1 d=1 | `T27_run68.log`, `T27_driver_*_run68.log`, `t27_summary_run68.out` |
| 69 | Default-build full regression; sanitizer probe | default (sha256 `968a5da2…f33f0c`, same as before the injection) | T00-T23 23/23; T24 `W 64/2/2 A 64/66/0`; T25 `64/64/audit 2/reuse 1` | `RESULTS_run69.md`, `full_run69.out`, `T24_summary_run69.out`, `T25_summary_run69.out`, `build_sanitize_run69.log` |

Default driver sha256: `968a5da2fc067cabaf6fb3d0093c7e1e72e37cd02695421568dbca5074f33f0c` (identical before and after the injection code was added).
Target cksum: default `3351322028 71936`, hardened `3249053733 71992`, injection build (final) `1652531714 72088`.
