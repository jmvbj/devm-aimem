/*
 * journal_poke - a test tool that directly corrupts /aimem_journal while the driver is down (T23, requirement 8.5)
 *
 *   journal_poke a [slot|hdr]   corrupt one spot in copy A: the entry at the given slot, or "hdr" for copy A's header;
 *                               default is the first valid entry (both checksums pass and byte count > 0)
 *   journal_poke b [slot]       corrupt both copies of the same entry; default auto-selected as above
 *   journal_poke c              corrupt both headers
 *
 * Must run as root with the driver stopped (otherwise the driver holds the mapping and writes interleave with the driver's journal updates).
 * Method: flip one byte in the target structure without recomputing the checksum, so the decode checksum necessarily fails.
 * Output lines start with "JPOKE " so scripts can grep them; bytes= is the corrupted entry's byte count, for T23 to
 * compare against the unattributed on the recovery line.
 */
#include <errno.h>
#include <fcntl.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include "journal.h"

/* whether the entry is valid in this copy: the flag is correct and the checksum passes */
static int entry_ok(const jnl_entry_t *e) {
    return e->valid == JNL_ENTRY_VALID && e->crc == jnl_entry_crc(e);
}

/* flip one byte at offset off in the structure (XOR 0x5A, so the content is guaranteed to change) */
static void flip_byte(void *base, size_t off) {
    ((uint8_t *)base)[off] ^= 0x5A;
}

/* choose the flip position within the entry: the first byte of the bytes field, which the checksum covers */
static void poke_entry(jnl_entry_t *e) {
    flip_byte(e, offsetof(jnl_entry_t, bytes));
}

/* header: flip the first byte of total_bytes[0], which the checksum covers */
static void poke_header(jnl_header_t *h) {
    flip_byte(h, offsetof(jnl_header_t, total_bytes));
}

/* parse a slot number, -1 if invalid */
static int parse_slot(const char *s) {
    char *end = NULL;
    errno = 0;
    unsigned long v = strtoul(s, &end, 10);
    if (errno || end == s || *end != '\0' || v >= JNL_SLOTS) return -1;
    return (int)v;
}

/* auto-select the first valid entry: both A and B pass the checksum and byte count > 0; -1 if none */
static int pick_slot(const jnl_file_t *f) {
    for (uint32_t i = 0; i < JNL_SLOTS; i++)
        if (entry_ok(&f->copy[0].e[i]) && entry_ok(&f->copy[1].e[i]) && f->copy[0].e[i].bytes > 0)
            return (int)i;
    return -1;
}

static void usage(void) {
    fprintf(stderr, "usage: journal_poke a [slot|hdr] | b [slot] | c\n");
}

int main(int argc, char **argv) {
    if (argc < 2 || argv[1][0] == '\0' || argv[1][1] != '\0' || argc > 3) { usage(); return 2; }
    const char mode = argv[1][0];
    if (mode != 'a' && mode != 'b' && mode != 'c') { usage(); return 2; }
    if (mode == 'c' && argc != 2) { usage(); return 2; }
    if (geteuid() != 0) { fprintf(stderr, "journal_poke: must run as root\n"); return 1; }

    int fd = shm_open("/aimem_journal", O_RDWR, 0);
    if (fd < 0) { fprintf(stderr, "journal_poke: shm_open /aimem_journal: %s\n", strerror(errno)); return 1; }
    struct stat st;
    if (fstat(fd, &st) != 0) { perror("journal_poke: fstat"); close(fd); return 1; }
    if ((size_t)st.st_size != sizeof(jnl_file_t)) {
        fprintf(stderr, "journal_poke: size %lld != expected %zu\n", (long long)st.st_size, sizeof(jnl_file_t));
        close(fd);
        return 1;
    }
    jnl_file_t *f = mmap(NULL, sizeof(jnl_file_t), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);   /* the descriptor is no longer needed once the mapping is set up */
    if (f == MAP_FAILED) { perror("journal_poke: mmap"); return 1; }

    /* before corrupting, summarize the currently readable entries for the script to compare */
    uint32_t nvalid = 0;
    uint64_t sum[JNL_TIERS] = {0, 0};
    for (uint32_t i = 0; i < JNL_SLOTS; i++) {
        const jnl_entry_t *e = &f->copy[0].e[i];
        if (entry_ok(e) && e->tier < JNL_TIERS) { nvalid++; sum[e->tier] += e->bytes; }
    }
    printf("JPOKE before valid_entries_A=%u bytes_bg=%llu bytes_safety=%llu\n", nvalid,
           (unsigned long long)sum[0], (unsigned long long)sum[1]);

    int rc = 0;
    if (mode == 'c') {
        poke_header(&f->copy[0].hdr);
        poke_header(&f->copy[1].hdr);
        printf("JPOKE mode=c headers=both bytes=0\n");
    } else if (mode == 'a' && argc == 3 && strcmp(argv[2], "hdr") == 0) {
        poke_header(&f->copy[0].hdr);
        printf("JPOKE mode=a target=header copy=A bytes=0\n");
    } else {
        int slot = -1;
        if (argc == 3) {
            slot = parse_slot(argv[2]);
            if (slot < 0) { fprintf(stderr, "journal_poke: bad slot '%s' (0..%d)\n", argv[2], JNL_SLOTS - 1); rc = 2; }
        } else {
            slot = pick_slot(f);
            if (slot < 0) { fprintf(stderr, "journal_poke: no valid entry with bytes > 0\n"); rc = 1; }
        }
        if (rc == 0) {
            jnl_entry_t *a = &f->copy[0].e[slot];
            if (!entry_ok(a) || (mode == 'b' && !entry_ok(&f->copy[1].e[slot]))) {
                fprintf(stderr, "journal_poke: slot %d is not a valid entry in the required copies\n", slot);
                rc = 1;
            } else {
                /* record the entry's info before corrupting it */
                printf("JPOKE mode=%c target=entry slot=%d copies=%s kind=%u tier=%u pid=%d bytes=%llu\n", mode, slot,
                       mode == 'a' ? "A" : "A+B", a->kind, a->tier, (int)a->pid, (unsigned long long)a->bytes);
                poke_entry(a);
                if (mode == 'b') poke_entry(&f->copy[1].e[slot]);
            }
        }
    }
    fflush(stdout);
    if (munmap(f, sizeof(jnl_file_t)) != 0) { perror("journal_poke: munmap"); rc = rc ? rc : 1; }
    return rc;
}
