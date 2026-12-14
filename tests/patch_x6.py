import os, sys
base = os.path.expanduser('~/qnx-projects/aimem-qnx8')
if 'typed_mem' in open(base + '/src/devm_aimem.c').read():
    print('already applied'); sys.exit(0)

def patch(path, pairs):
    t = open(path, encoding='utf-8').read()
    for old, new in pairs:
        c = t.count(old)
        if c != 1:
            print('PATCH FAIL %s count=%d: %s' % (path, c, old[:90].replace('\n', '\\n')))
            sys.exit(1)
        t = t.replace(old, new)
    open(path, 'w', encoding='utf-8').write(t)

patch(base + '/src/devm_aimem.c', [
('''    uint64_t block_bytes;
    uidset_t safety_uids;''', '''    uint64_t block_bytes;
    char     typed_mem[AIMEM_MAX_PATH_LEN]; /* empty: system RAM; else e.g. "/below4G" */
    uidset_t safety_uids;'''),
('''    int       vault_fd;''', '''    int       tymem_fd;    /* typed-memory object backing arena blocks, or -1 */
    int       vault_fd;'''),
('''        else if (sec == S_POOL && num && !strcmp(k, "block_kb")) {''', '''        else if (sec == S_POOL && !strcmp(k, "typed_mem")) {
            ok = v[0] == '/' && strlen(v) < sizeof(cfg.typed_mem);
            if (ok) snprintf(cfg.typed_mem, sizeof(cfg.typed_mem), "%s", v);
        }
        else if (sec == S_POOL && num && !strcmp(k, "block_kb")) {'''),
('''static int block_create(int *out_fd) {
    int fd = shm_open(SHM_ANON, O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return errno;
    if (shm_ctl(fd, SHMCTL_ANON | SHMCTL_REVOCABLE | SHMCTL_SEAL, 0, cfg.block_bytes) != 0) {''',
'''static int block_create(int *out_fd) {
    int fd = shm_open(SHM_ANON, O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return errno;
    /* With a typed-memory backend the third argument is the typed-memory fd (opened with
     * POSIX_TYPED_MEM_ALLOCATE; ALLOCATE_CONTIG makes this call fail with EBADF). */
    int flags = SHMCTL_ANON | SHMCTL_REVOCABLE | SHMCTL_SEAL | (g.tymem_fd >= 0 ? SHMCTL_TYMEM : 0);
    uint64_t arg = g.tymem_fd >= 0 ? (uint64_t)g.tymem_fd : 0;
    if (shm_ctl(fd, flags, arg, cfg.block_bytes) != 0) {'''),
('''    if (vault_init() != 0) { perror("[devm-aimem] vault"); return EXIT_FAILURE; }''',
'''    g.tymem_fd = -1;
    if (cfg.typed_mem[0]) {
        g.tymem_fd = posix_typed_mem_open(cfg.typed_mem, O_RDWR, POSIX_TYPED_MEM_ALLOCATE);
        if (g.tymem_fd < 0) {
            fprintf(stderr, "[devm-aimem] refusing to start: typed memory %s: %s\\n", cfg.typed_mem, strerror(errno));
            return EXIT_FAILURE;
        }
    }
    if (vault_init() != 0) { perror("[devm-aimem] vault"); return EXIT_FAILURE; }'''),
('''    P("devm-aimem  abi=0x%08x  block=%llu KiB\\n", s.abi_version, (unsigned long long)(s.block_bytes >> 10));''',
 '''    P("devm-aimem  abi=0x%08x  block=%llu KiB  arena backend=%s\\n", s.abi_version,
      (unsigned long long)(s.block_bytes >> 10), cfg.typed_mem[0] ? cfg.typed_mem : "system RAM");'''),
('''    printf("[devm-aimem] ready at %s  pool=%llu MiB block=%llu KiB safety_reserved=%llu MiB grace=%u ms%s\\n",''',
 '''    printf("[devm-aimem] arena backend: %s\\n", cfg.typed_mem[0] ? cfg.typed_mem : "system RAM");
    printf("[devm-aimem] ready at %s  pool=%llu MiB block=%llu KiB safety_reserved=%llu MiB grace=%u ms%s\\n",'''),
])

# demo: show where the arena physically lives
patch(base + '/src/aimem_demo.c', [
('''    memset(aimem_arena_base(a), 0x5A, aimem_arena_size(a));''',
 '''    memset(aimem_arena_base(a), 0x5A, aimem_arena_size(a));
    if (getenv("AIMEM_SHOW_PHYS")) {
        off64_t phys = 0;
        size_t contig = 0;
        if (mem_offset64(aimem_arena_base(a), NOFD, 4096, &phys, &contig) == 0)
            printf("[safety %d] first block at physical 0x%llx (%s 4 GiB)\\n", (int)getpid(),
                   (unsigned long long)phys, (uint64_t)phys < 0x100000000ULL ? "below" : "ABOVE");
        else
            printf("[safety %d] mem_offset64: %s\\n", (int)getpid(), strerror(errno));
    }'''),
])
print('PATCH OK')
