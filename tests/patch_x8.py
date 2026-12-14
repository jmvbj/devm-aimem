import os, sys
base = os.path.expanduser('~/qnx-projects/aimem-qnx8')
if 'pcibar_init' in open(base + '/src/devm_aimem.c').read():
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
('''#include <openssl/evp.h>''', '''#include <pci/pci.h>
#include <openssl/evp.h>'''),
('''    char     typed_mem[AIMEM_MAX_PATH_LEN]; /* empty: system RAM; else e.g. "/below4G" */''',
 '''    char     typed_mem[AIMEM_MAX_PATH_LEN]; /* empty: system RAM; else e.g. "/below4G" */
    uint32_t pci_vid, pci_did, pci_bar;     /* pci_vid != 0: arena blocks are carved out of this PCI BAR */'''),
('''        else if (sec == S_POOL && !strcmp(k, "typed_mem")) {''',
 '''        else if (sec == S_POOL && !strcmp(k, "pci_device")) {
            unsigned vid = 0, did = 0;
            char tail = 0;
            ok = sscanf(v, "%x:%x%c", &vid, &did, &tail) == 2 && vid && vid < 0xffff && did < 0xffff;
            cfg.pci_vid = vid;
            cfg.pci_did = did;
        }
        else if (sec == S_POOL && num && !strcmp(k, "pci_bar")) { cfg.pci_bar = (uint32_t)n; ok = n <= 5; }
        else if (sec == S_POOL && !strcmp(k, "typed_mem")) {'''),
('''    if (!rc && cfg.require_sig && !cfg.pubkey[0]) {''',
 '''    if (!rc && cfg.pci_vid && cfg.typed_mem[0]) { fprintf(stderr, "config: pci_device and typed_mem exclude each other\\n"); rc = EINVAL; }
    if (!rc && cfg.require_sig && !cfg.pubkey[0]) {'''),
('''    int       tymem_fd;    /* typed-memory object backing arena blocks, or -1 */''',
 '''    int       tymem_fd;    /* typed-memory object backing arena blocks, or -1 */
    /* PCI BAR backend: every block is carved at start-up (creating physical objects needs abilities
     * that are dropped afterwards), handed out, zeroed on release and reused. */
    pthread_mutex_t dev_lock;
    uint32_t  dev_n;
    int       dev_fd[AIMEM_MAX_ARENAS];
    uint8_t  *dev_ptr[AIMEM_MAX_ARENAS];
    bool      dev_used[AIMEM_MAX_ARENAS];
    uint64_t  bar_paddr, bar_size;'''),
# block_create / block_release
('''static int block_create(int *out_fd) {
    int fd = shm_open(SHM_ANON, O_RDWR | O_CREAT | O_TRUNC, 0600);''',
 '''static int block_create(int *out_fd) {
    if (g.dev_n) {
        int e = ENOMEM;
        pthread_mutex_lock(&g.dev_lock);
        for (uint32_t i = 0; i < g.dev_n; i++) {
            if (g.dev_used[i]) continue;
            g.dev_used[i] = true;
            *out_fd = g.dev_fd[i];
            e = EOK;
            break;
        }
        pthread_mutex_unlock(&g.dev_lock);
        return e;
    }
    int fd = shm_open(SHM_ANON, O_RDWR | O_CREAT | O_TRUNC, 0600);'''),
('''static void account(uint32_t tier, int64_t delta) {''',
 '''/* Give a block back. System RAM / typed memory: destroy it. PCI BAR: zero it and reuse it. Callers have
 * already revoked every client mapping, so zeroing here means no data reaches the next client. */
static void block_release(int fd) {
    if (!g.dev_n) { close(fd); return; }
    pthread_mutex_lock(&g.dev_lock);
    for (uint32_t i = 0; i < g.dev_n; i++) {
        if (g.dev_fd[i] != fd) continue;
        memset(g.dev_ptr[i], 0, cfg.block_bytes);
        g.dev_used[i] = false;
        break;
    }
    pthread_mutex_unlock(&g.dev_lock);
}

static void account(uint32_t tier, int64_t delta) {'''),
('''        close(a->fd[i]); /* never recycled: the next client always gets a fresh, zeroed block */''',
 '''        block_release(a->fd[i]); /* destroyed, or (PCI BAR) zeroed: the next client never sees this data */'''),
('''        if (e == EOK && shm_create_handle(fd, a->pid, O_RDWR, &req->handles[k], SHM_CREATE_HANDLE_OPT_NOFD) != 0) {
            e = errno;
            close(fd);
        }''', '''        if (e == EOK && shm_create_handle(fd, a->pid, O_RDWR, &req->handles[k], SHM_CREATE_HANDLE_OPT_NOFD) != 0) {
            e = errno;
            block_release(fd);
        }'''),
('''            if (!m || m->nready >= want) { close(fd); break; }''',
 '''            if (!m || m->nready >= want) { block_release(fd); break; }'''),
('''            while (m->nready) close(m->ready[--m->nready]);''',
 '''            while (m->nready) block_release(m->ready[--m->nready]);'''),
# init
('''static int vault_init(void) {''', '''/* Carve the configured pool out of a PCI BAR. Runs before procmgr_ability() drops IO and MEM_PHYS. */
static int pcibar_init(void) {
    if (ThreadCtl(_NTO_TCTL_IO_LEVEL, (void *)_NTO_IO_LEVEL_1) == -1) { perror("ThreadCtl(IO_LEVEL)"); return -1; }
    pci_bdf_t bdf = pci_device_find(0, (pci_vid_t)cfg.pci_vid, (pci_did_t)cfg.pci_did, PCI_CCODE_ANY);
    if (bdf == PCI_BDF_NONE) { fprintf(stderr, "pci device %04x:%04x not found\\n", cfg.pci_vid, cfg.pci_did); return -1; }
    pci_err_t err = PCI_ERR_OK;
    pci_devhdl_t hdl = pci_device_attach(bdf, pci_attachFlags_EXCLUSIVE_OWNER, &err); /* kept for our lifetime */
    if (!hdl) { fprintf(stderr, "pci_device_attach failed (%d)\\n", (int)err); return -1; }
    pci_ba_t ba[7];
    int_t nba = 7;
    if (pci_device_read_ba(hdl, &nba, ba, pci_reqType_e_UNSPECIFIED) != PCI_ERR_OK) { fprintf(stderr, "read_ba failed\\n"); return -1; }
    for (int i = 0; i < nba; i++)
        if (ba[i].bar_num == (int_t)cfg.pci_bar) { g.bar_paddr = ba[i].addr; g.bar_size = ba[i].size; }
    if (!g.bar_size) { fprintf(stderr, "BAR%u not present\\n", cfg.pci_bar); return -1; }
    if (cfg.pool_bytes > g.bar_size) {
        fprintf(stderr, "[devm-aimem] pool reduced from %llu to %llu MiB (BAR size)\\n",
                (unsigned long long)(cfg.pool_bytes >> 20), (unsigned long long)(g.bar_size >> 20));
        cfg.pool_bytes = g.bar_size;
    }
    if (cfg.safety_reserved > cfg.pool_bytes) { fprintf(stderr, "safety reservation larger than the BAR\\n"); return -1; }
    uint32_t n = (uint32_t)(cfg.pool_bytes / cfg.block_bytes);
    if (n > AIMEM_MAX_ARENAS) n = AIMEM_MAX_ARENAS;
    cfg.pool_bytes = (uint64_t)n * cfg.block_bytes;
    for (uint32_t i = 0; i < n; i++) {
        int fd = shm_open(SHM_ANON, O_RDWR | O_CREAT | O_TRUNC, 0600);
        if (fd < 0 || shm_ctl(fd, SHMCTL_PHYS | SHMCTL_REVOCABLE | SHMCTL_SEAL,
                              g.bar_paddr + (uint64_t)i * cfg.block_bytes, cfg.block_bytes) != 0) {
            perror("shm_ctl(SHMCTL_PHYS) on BAR");
            return -1;
        }
        uint8_t *p = mmap(NULL, cfg.block_bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (p == MAP_FAILED) { perror("mmap BAR block"); return -1; }
        memset(p, 0, cfg.block_bytes);
        g.dev_fd[i] = fd;
        g.dev_ptr[i] = p;
        g.dev_used[i] = false;
    }
    g.dev_n = n;
    printf("[devm-aimem] arena backend: PCI %04x:%04x BAR%u @0x%llx, %u blocks of %llu KiB (zeroed on release)\\n",
           cfg.pci_vid, cfg.pci_did, cfg.pci_bar, (unsigned long long)g.bar_paddr, n,
           (unsigned long long)(cfg.block_bytes >> 10));
    return 0;
}

static int vault_init(void) {'''),
('''    if (vault_init() != 0) { perror("[devm-aimem] vault"); return EXIT_FAILURE; }''',
 '''    pthread_mutex_init(&g.dev_lock, NULL);
    if (cfg.pci_vid && pcibar_init() != 0) { fprintf(stderr, "[devm-aimem] refusing to start: PCI BAR backend\\n"); return EXIT_FAILURE; }
    if (vault_init() != 0) { perror("[devm-aimem] vault"); return EXIT_FAILURE; }'''),
('''    printf("[devm-aimem] arena backend: %s\\n", cfg.typed_mem[0] ? cfg.typed_mem : "system RAM");''',
 '''    if (!g.dev_n) printf("[devm-aimem] arena backend: %s\\n", cfg.typed_mem[0] ? cfg.typed_mem : "system RAM");'''),
('''    P("devm-aimem  abi=0x%08x  block=%llu KiB  arena backend=%s\\n", s.abi_version,
      (unsigned long long)(s.block_bytes >> 10), cfg.typed_mem[0] ? cfg.typed_mem : "system RAM");''',
 '''    if (g.dev_n) {
        uint32_t used = 0;
        for (uint32_t i = 0; i < g.dev_n; i++) used += g.dev_used[i];
        P("devm-aimem  abi=0x%08x  block=%llu KiB  arena backend=PCI %04x:%04x BAR%u @0x%llx (%u/%u blocks in use)\\n",
          s.abi_version, (unsigned long long)(s.block_bytes >> 10), cfg.pci_vid, cfg.pci_did, cfg.pci_bar,
          (unsigned long long)g.bar_paddr, used, g.dev_n);
    } else {
        P("devm-aimem  abi=0x%08x  block=%llu KiB  arena backend=%s\\n", s.abi_version,
          (unsigned long long)(s.block_bytes >> 10), cfg.typed_mem[0] ? cfg.typed_mem : "system RAM");
    }'''),
])
patch(base + '/Makefile', [
('''	$(CC) $(CFLAGS) src/devm_aimem.c -o $@ -lslog2 -lcrypto''', '''	$(CC) $(CFLAGS) src/devm_aimem.c -o $@ -lslog2 -lcrypto -lpci'''),
])
print('PATCH OK')
