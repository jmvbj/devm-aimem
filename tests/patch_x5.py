import os, sys
base = os.path.expanduser('~/qnx-projects/aimem-qnx8')
if 'verify_signature' in open(base + '/src/devm_aimem.c').read():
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
('''#include "aimem_proto.h"''', '''#include <openssl/evp.h>
#include <openssl/pem.h>

#include "aimem_proto.h"'''),
# config
('''    char     typed_mem[AIMEM_MAX_PATH_LEN]; /* empty: system RAM; else e.g. "/below4G" */''',
 '''    char     typed_mem[AIMEM_MAX_PATH_LEN]; /* empty: system RAM; else e.g. "/below4G" */
    char     pubkey[AIMEM_MAX_PATH_LEN];    /* Ed25519 public key (PEM); empty: no signature check */
    bool     require_sig;                   /* refuse every image without a valid <file>.sig */'''),
('''    enum { S_NONE, S_POOL, S_SAFETY, S_BG, S_LOADER, S_MODEL, S_PRESSURE } sec = S_NONE;''',
 '''    enum { S_NONE, S_POOL, S_SAFETY, S_BG, S_LOADER, S_MODEL, S_PRESSURE, S_TRUST } sec = S_NONE;'''),
('''            else if (!strcmp(nm, "pressure")) sec = S_PRESSURE;''',
 '''            else if (!strcmp(nm, "pressure")) sec = S_PRESSURE;
            else if (!strcmp(nm, "trust")) sec = S_TRUST;'''),
('''        else if (sec == S_PRESSURE && num && !strcmp(k, "elevated_pct")) {''',
 '''        else if (sec == S_TRUST && !strcmp(k, "pubkey")) {
            ok = v[0] == '/' && strlen(v) < sizeof(cfg.pubkey);
            if (ok) snprintf(cfg.pubkey, sizeof(cfg.pubkey), "%s", v);
        }
        else if (sec == S_TRUST && !strcmp(k, "require")) { cfg.require_sig = !strcmp(v, "yes"); ok = cfg.require_sig || !strcmp(v, "no"); }
        else if (sec == S_PRESSURE && num && !strcmp(k, "elevated_pct")) {'''),
('''    if (!rc && cfg.critical_pct > cfg.elevated_pct) {''',
 '''    if (!rc && cfg.require_sig && !cfg.pubkey[0]) { fprintf(stderr, "config: [trust] require=yes needs pubkey=\\n"); rc = EINVAL; }
    if (!rc && cfg.critical_pct > cfg.elevated_pct) {'''),
# state
('''    int       tymem_fd;    /* typed-memory object backing arena blocks, or -1 */''',
 '''    int       tymem_fd;    /* typed-memory object backing arena blocks, or -1 */
    EVP_PKEY *pubkey;      /* loaded before /dev/aimem appears */
    uint64_t  n_sig_ok, n_sig_rejected;'''),
# model: remember that it was verified
('''    uint32_t kind;
    bool     has_readers;    /* if set, only these uids may map the entry */''',
 '''    uint32_t kind;
    bool     sig_verified;   /* Ed25519 signature checked at load */
    bool     has_readers;    /* if set, only these uids may map the entry */'''),
# verification helper, placed before register_model
('''static int register_model(aimem_register_model_t *r, uint32_t kind, const uidset_t *readers) {''',
 '''/* Verify the detached Ed25519 signature <path>.sig over the exact file bytes.
 * Returns EOK, ENOENT (no signature file), or EBADMSG (bad signature). */
static int verify_signature(const char *path, const uint8_t *data, size_t len) {
    char sp[AIMEM_MAX_PATH_LEN + 8];
    snprintf(sp, sizeof(sp), "%s.sig", path);
    int fd = open(sp, O_RDONLY);
    if (fd < 0) return ENOENT;
    uint8_t sig[128];
    ssize_t n = read(fd, sig, sizeof(sig));
    close(fd);
    if (n != 64) return EBADMSG; /* Ed25519 signatures are exactly 64 bytes */
    EVP_MD_CTX *ctx = EVP_MD_CTX_new();
    int ok = ctx && EVP_DigestVerifyInit(ctx, NULL, NULL, NULL, g.pubkey) == 1 &&
             EVP_DigestVerify(ctx, sig, (size_t)n, data, len) == 1;
    EVP_MD_CTX_free(ctx);
    return ok ? EOK : EBADMSG;
}

static int register_model(aimem_register_model_t *r, uint32_t kind, const uidset_t *readers) {'''),
('''    close(ffd);

    uint64_t sum = fnv1a(dst, aligned);''', '''    close(ffd);

    bool verified = false;
    if (g.pubkey) {
        uint64_t t0 = now_ns();
        int sv = verify_signature(r->file_path, dst, (size_t)st.st_size);
        uint64_t us = (now_ns() - t0) / 1000ULL;
        if (sv == EOK) {
            verified = true;
            g.n_sig_ok++;
            AUDIT(SLOG2_INFO, "SIGNATURE: '%s' ok (ed25519, %lld bytes, %llu us)", r->name, (long long)st.st_size,
                  (unsigned long long)us);
        } else if (sv == EBADMSG || cfg.require_sig) {
            g.n_sig_rejected++;
            AUDIT(SLOG2_ERROR, "SIGNATURE: '%s' REJECTED (%s)", r->name, sv == ENOENT ? "no .sig file" : "bad signature");
            memset(dst, 0, aligned); /* nothing of the rejected image stays in the vault */
            return EBADMSG;
        }
    }

    uint64_t sum = fnv1a(dst, aligned);'''),
('''    m->kind = kind;''', '''    m->kind = kind;
    m->sig_verified = verified;'''),
# status line
('''              m->has_readers ? " readers=restricted" : "");''', '''              m->has_readers ? " readers=restricted" : "", m->sig_verified ? " signed=ed25519" : "");'''),
('''ws_used=%llu/%llu MiB ready_blocks=%u%s\\n",''', '''ws_used=%llu/%llu MiB ready_blocks=%u%s%s\\n",'''),
('''    P("level   %s  (elevated''', '''    if (g.pubkey) P("trust   ed25519 signatures %s  verified=%llu rejected=%llu\\n",
                    cfg.require_sig ? "required" : "checked when present", (unsigned long long)g.n_sig_ok,
                    (unsigned long long)g.n_sig_rejected);
    P("level   %s  (elevated'''),
# load the key before the manifest
('''    if (vault_init() != 0) { perror("[devm-aimem] vault"); return EXIT_FAILURE; }''',
 '''    if (vault_init() != 0) { perror("[devm-aimem] vault"); return EXIT_FAILURE; }
    if (cfg.pubkey[0]) {
        FILE *kf = fopen(cfg.pubkey, "r");
        g.pubkey = kf ? PEM_read_PUBKEY(kf, NULL, NULL, NULL) : NULL;
        if (kf) fclose(kf);
        if (!g.pubkey || EVP_PKEY_get_base_id(g.pubkey) != EVP_PKEY_ED25519) {
            fprintf(stderr, "[devm-aimem] refusing to start: %s is not an Ed25519 public key\\n", cfg.pubkey);
            return EXIT_FAILURE;
        }
        printf("[devm-aimem] trust: ed25519 key %s, signatures %s\\n", cfg.pubkey,
               cfg.require_sig ? "required" : "checked when present");
    }'''),
])

patch(base + '/Makefile', [
('''	$(CC) $(CFLAGS) src/devm_aimem.c -o $@ -lslog2''', '''	$(CC) $(CFLAGS) src/devm_aimem.c -o $@ -lslog2 -lcrypto'''),
])
print('PATCH OK')
